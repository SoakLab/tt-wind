// SPDX-License-Identifier: Apache-2.0
//! tt-smi for Windows: the status of Tenstorrent cards with the tt-wind driver.
//! Works like Tenstorrent's tt-smi, but is written anew and talks to the driver directly.

mod driver;
mod galaxy;
mod host;
mod reset;
mod screen;
mod snapshot;
mod status;
mod tags;

use std::io::{IsTerminal, Write};
use std::path::PathBuf;
use std::process::ExitCode;

use driver::{Card, Chip};
use status::Status;

const HELP: &str = "\
Shows Tenstorrent Blackhole and Wormhole cards that run with the tt-wind driver.

usage: tt-smi                     live view of all cards; h shows its keys
       tt-smi -c                  the same without the column about this PC
       tt-smi -ls                 list the cards
       tt-smi -s                  print everything about all cards as JSON
       tt-smi -f [file]           save that to a file, without a name in tt_smi_logs
       tt-smi -r [cards]          restart the cards, unless a program uses them
       tt-smi -glx_reset          restart all cards of a Galaxy server at once
       tt-smi -glx_reset_auto     the same, up to three times if a card does not come back
       tt-smi -glx_list_tray_to_device   which card of a Galaxy is on which tray
       tt-smi -v                  version

Cards have the numbers that tt-metal uses, from 0. To choose some for -r, give numbers or
bus IDs: tt-smi -r 0,2 or tt-smi -r 0000:02:00.0. ttwind-info counts the cards from 1.
Only the restarts change something. Everything else leaves a card at rest as it is.

Wormhole cards and Galaxy servers were never tried, only the p150a was. To restart
one of them, add --untried.";

#[derive(Debug, PartialEq)]
enum Action {
    Screen { sidebar: bool },
    List,
    Print,
    Save(Option<PathBuf>),
    PrintAndSave(Option<PathBuf>),
    Reset(Vec<String>),
    ResetGalaxy { tries: u32 },
    Trays,
    Help,
    Version,
}

/// The action, and whether `--untried` was there.
fn parse(args: impl IntoIterator<Item = String>) -> Result<(Action, bool), String> {
    // --name=value is the same as --name value
    let split = |arg: String| match arg.split_once('=') {
        Some((name, value)) if name.starts_with("--") => vec![name.to_string(), value.to_string()],
        _ => vec![arg],
    };
    let mut args = args.into_iter().flat_map(split).peekable();
    let mut action = None;
    let mut sidebar = true;
    let mut untried = false;
    while let Some(arg) = args.next() {
        let next = match arg.as_str() {
            "-h" | "--help" => return Ok((Action::Help, false)),
            "-v" | "--version" => return Ok((Action::Version, false)),
            "-ls" | "--list" => Action::List,
            "-s" | "--snapshot" => Action::Print,
            "-f" | "--filename" => match args.next_if(|next| next == "-" || !next.starts_with('-')) {
                Some(name) if name == "-" => Action::Print,
                name => Action::Save(name.map(PathBuf::from)),
            },
            "-r" | "--reset" => Action::Reset(std::iter::from_fn(|| args.next_if(|next| !next.starts_with('-'))).collect()),
            "-glx_reset" | "--galaxy_6u_trays_reset" => Action::ResetGalaxy { tries: 1 },
            "-glx_reset_auto" | "--galaxy_6u_trays_reset_auto" => Action::ResetGalaxy { tries: 3 },
            "-glx_list_tray_to_device" | "--galaxy_6u_list_tray_to_device" => Action::Trays,
            "--untried" => {
                untried = true;
                continue;
            }
            "-c" | "--compact" => {
                sidebar = false;
                continue;
            }
            // Options of Tenstorrent's tt-smi that change nothing here, so that scripts with them go on working:
            // this program never uses the network, the driver itself waits for a card after a reset, there are no
            // cards behind other cards, and neither luwen nor tt-umd is needed to read one.
            "--offline" | "--snapshot_no_tty" | "--no_reinit" | "--eth_train_skip" | "-l" | "--local" | "--use_luwen" => continue,
            _ => return Err(format!("Unknown option {arg}. tt-smi -h lists all.")),
        };
        action = Some(match (action, next) {
            (None, next) => next,
            (Some(earlier), next) if earlier == next => next,
            // Tenstorrent's tt-smi accepts both and then writes no file. Whoever names one wants it.
            (Some(Action::Print), Action::Save(file)) | (Some(Action::Save(file)), Action::Print) => Action::PrintAndSave(file),
            _ => return Err("Only one of -ls, -s, -f, -r and -glx_... at a time.".to_string()),
        });
    }
    let action = action.unwrap_or(Action::Screen { sidebar });
    if untried && !matches!(action, Action::Reset(_) | Action::ResetGalaxy { .. }) {
        return Err("--untried belongs to -r and -glx_reset.".to_string());
    }
    Ok((action, untried))
}

fn main() -> ExitCode {
    let done = parse(std::env::args().skip(1)).and_then(run);
    done.unwrap_or_else(|problem| {
        eprintln!("tt-smi: {problem}");
        ExitCode::FAILURE
    })
}

fn run((action, untried): (Action, bool)) -> Result<ExitCode, String> {
    match action {
        Action::Help => print(HELP)?,
        Action::Version => print(env!("CARGO_PKG_VERSION"))?,
        _ => {
            let cards = driver::cards().map_err(|error| error.to_string())?;
            if cards.is_empty() {
                return Err("No card with the tt-wind driver found. Device Manager shows it under \"Neural processors\".".into());
            }
            return run_with(action, untried, cards);
        }
    }
    Ok(ExitCode::SUCCESS)
}

fn run_with(action: Action, untried: bool, cards: Vec<Card>) -> Result<ExitCode, String> {
    let all_well = match &action {
        Action::Reset(targets) => reset::reset(&cards, targets, untried)?,
        Action::ResetGalaxy { tries } => galaxy::reset(&cards, *tries, untried)?,
        Action::Trays => {
            print(&galaxy::trays(&cards)?)?;
            true
        }
        Action::List => {
            let answers = read(&cards);
            print(&list(&answers))?;
            complain(&answers)
        }
        Action::Print | Action::Save(_) | Action::PrintAndSave(_) => {
            let answers = read(&cards);
            let me = std::process::id();
            let programs = answers.iter().enumerate().flat_map(|(card, answer)| {
                let ids = answer.iter().flat_map(|reading| &reading.processes);
                ids.filter(|id| **id != me).map(move |id| (card, host::process(*id)))
            });
            let driver = cards[0].driver_version().unwrap_or_else(|| "not found".into());
            let time = host::now();
            let json = snapshot::snapshot(&host::host(), &driver, time, &answers, &programs.collect::<Vec<_>>());
            let text = snapshot::to_text(&json);
            let prints = !matches!(action, Action::Save(_));
            if let Action::Save(file) | Action::PrintAndSave(file) = &action {
                let file = file.clone().map_or_else(|| default_file(time), Ok)?;
                save(&file, &text).map_err(|error| format!("{}: {error}", file.display()))?;
                let saved = format!("Saved tt-smi log to: {}", file.display());
                // a program that reads the JSON gets nothing else
                if prints { eprintln!("{saved}") } else { print(&saved)? }
            }
            if prints {
                print(&text)?;
            }
            complain(&answers)
        }
        _ => {
            if !std::io::stdout().is_terminal() || !std::io::stdin().is_terminal() {
                return Err("The live view needs a terminal. tt-smi -s prints everything as text.".into());
            }
            screen::run(action == Action::Screen { sidebar: true }).map_err(|error| error.to_string())?;
            true
        }
    };
    Ok(if all_well { ExitCode::SUCCESS } else { ExitCode::FAILURE })
}

/// Unlike println!, a reader that has seen enough, like `head`, is no reason to crash.
fn print(text: &str) -> Result<(), String> {
    match writeln!(std::io::stdout(), "{text}") {
        Err(error) if error.kind() != std::io::ErrorKind::BrokenPipe => Err(error.to_string()),
        _ => Ok(()),
    }
}

fn read(cards: &[Card]) -> Vec<snapshot::Answer> {
    let one = |card: &Card| {
        let watcher = card.watch().map_err(|error| ("N/A".to_string(), driver::explain(&error)))?;
        let bus_id = || watcher.place().map_or("N/A".into(), |place| place.bus_id);
        watcher.read().map_err(|error| (bus_id(), driver::explain(&error)))
    };
    cards.iter().map(one).collect()
}

/// Says on the error output which cards did not answer; true when all did.
fn complain(answers: &[snapshot::Answer]) -> bool {
    for (number, answer) in answers.iter().enumerate() {
        if let Err((bus_id, problem)) = answer {
            eprintln!("tt-smi: card {number} ({bus_id}): {problem}");
        }
    }
    answers.iter().all(Result::is_ok)
}

fn list(answers: &[snapshot::Answer]) -> String {
    let mut lines =
        vec![format!("{:<4} {:<13} {:<14} {:<17} {:<9} {}", "Card", "Bus ID", "Board", "Board ID", "Slot", "Restart (-r)")];
    for (number, answer) in answers.iter().enumerate() {
        lines.push(match answer {
            Ok(reading) => {
                let status = Status::of(reading);
                let id = status.board_id.map_or("N/A".into(), |id| format!("{id:016x}"));
                let slot = format!("Gen{} x{}", reading.link.speed, reading.link.width);
                let restart = match status.board_type {
                    board if board.starts_with("p300") => "no",
                    board if board.contains("galaxy") || reading.chip == Chip::Wormhole => "--untried",
                    _ => "yes",
                };
                format!("{number:<4} {:<13} {:<14} {id:<17} {slot:<9} {restart}", reading.bus_id, status.board_type)
            }
            Err((bus_id, _)) => format!("{number:<4} {bus_id:<13} does not answer"),
        });
    }
    lines.join("\n")
}

/// In the folder that Tenstorrent's tt-smi uses, with its name, but without the colons that Windows does not allow.
fn default_file([year, month, day, hour, minute, second, _]: [u16; 7]) -> Result<PathBuf, String> {
    let home = std::env::home_dir().ok_or("This user has no folder. Give a file name after -f.")?;
    let name = format!("{month:02}-{day:02}-{year}_{hour:02}-{minute:02}-{second:02}_results.json");
    Ok(home.join("tt_smi_logs").join(name))
}

fn save(file: &std::path::Path, text: &str) -> std::io::Result<()> {
    if let Some(folder) = file.parent() {
        std::fs::create_dir_all(folder)?;
    }
    std::fs::write(file, text)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parsed(line: &str) -> Result<Action, String> {
        parse(line.split_whitespace().map(String::from)).map(|(action, _)| action)
    }

    #[test]
    fn options() {
        let texts = |texts: &[&str]| texts.iter().map(|t| t.to_string()).collect::<Vec<_>>();
        assert_eq!(parsed(""), Ok(Action::Screen { sidebar: true }));
        assert_eq!(parsed("--offline -c"), Ok(Action::Screen { sidebar: false }));
        assert_eq!(parsed("-s --snapshot_no_tty"), Ok(Action::Print));
        assert_eq!(parsed("-f -"), Ok(Action::Print));
        assert_eq!(parsed("-f"), Ok(Action::Save(None)));
        assert_eq!(parsed("-f a.json"), Ok(Action::Save(Some("a.json".into()))));
        assert_eq!(parsed("-s -f a.json"), Ok(Action::PrintAndSave(Some("a.json".into()))));
        assert_eq!(parsed("-f --snapshot"), Ok(Action::PrintAndSave(None)));
        assert_eq!(parsed("-ls --use_luwen --local"), Ok(Action::List));
        assert_eq!(parsed("-r"), Ok(Action::Reset(vec![])));
        assert_eq!(parsed("-r 0,1 2 --no_reinit"), Ok(Action::Reset(texts(&["0,1", "2"]))));
        assert_eq!(parsed("--reset=1"), Ok(Action::Reset(texts(&["1"]))));
        assert_eq!(parsed("-glx_reset"), Ok(Action::ResetGalaxy { tries: 1 }));
        assert_eq!(parsed("--galaxy_6u_trays_reset_auto --no_reinit"), Ok(Action::ResetGalaxy { tries: 3 }));
        assert_eq!(parsed("-glx_list_tray_to_device"), Ok(Action::Trays));
        for (line, untried) in [("-r 0", false), ("-r 0 --untried", true), ("--untried -glx_reset", true)] {
            assert_eq!(parse(line.split(' ').map(String::from)).unwrap().1, untried, "{line}");
        }
        for wrong in ["-x", "-s -r", "-f a -r", "-r -glx_reset", "-glx", "--untried", "-ls --untried", "0", "-r -1", "--json"] {
            assert!(parsed(wrong).is_err(), "{wrong}");
        }
    }

    #[test]
    fn lists_every_card() {
        let p300 = |chip: u32| {
            let telemetry = vec![(tags::BOARD_ID_HIGH, 0x450), (tags::BOARD_ID_LOW, 1)];
            Ok(driver::Reading { bus_id: format!("0000:0{chip}:00.0"), telemetry, ..Default::default() })
        };
        let n150 = driver::Reading {
            chip: Chip::Wormhole,
            telemetry: vec![(tags::BOARD_ID_HIGH, 0x180), (tags::BOARD_ID_LOW, 1)],
            ..Default::default()
        };
        let text = list(&[p300(1), Err(("0000:02:00.0".into(), "hung".into())), p300(3), Ok(n150)]);
        let lines: Vec<&str> = text.lines().collect();
        assert_eq!(lines.len(), 5);
        assert!(lines[4].contains("n150") && lines[4].ends_with("--untried"));
        assert!(lines[2].starts_with("1    0000:02:00.0  does not answer"));
        assert!(lines[3].starts_with("2    0000:03:00.0  p300a") && lines[3].ends_with("no"));
    }
}
