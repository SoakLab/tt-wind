// SPDX-License-Identifier: Apache-2.0
//! `tt-smi -r`: chooses the cards and restarts them one after the other, as `ttwind-info reset` does it.
//! `galaxy.rs` restarts all cards of a Galaxy at once.

use std::io;
use std::time::Duration;

use windows_sys::Win32::Foundation::{ERROR_BUSY, ERROR_NOT_SUPPORTED};

use crate::driver::{self, Card, Chip, Place};
use crate::{galaxy, host};

/// Restarts the chosen cards. False when one of them did not come back or was refused.
pub fn reset(cards: &[Card], targets: &[String], untried: bool) -> Result<bool, String> {
    let places: Vec<Option<Place>> = cards.iter().map(|card| card.watch().and_then(|card| card.place()).ok()).collect();
    let bus_ids: Vec<String> =
        places.iter().map(|place| place.as_ref().map_or("unknown".into(), |place| place.bus_id.clone())).collect();
    let chosen = choose(targets, &bus_ids)?;
    let new = chosen.iter().find_map(|number| never_tried(cards[*number].chip, places[*number].as_ref()?.board));
    if let Some(what) = new.filter(|_| !untried) {
        return Err(self::untried(what));
    }
    let mut all_done = true;
    for number in chosen {
        println!("Card {number} ({}): restarting, this can take a minute ...", bus_ids[number]);
        let result = cards[number].open().and_then(|card| restart(|| card.start(), || card.finish(), std::thread::sleep));
        match result {
            Ok(()) => println!("Card {number}: done. The first program that uses it waits up to 40 seconds for its Ethernet."),
            Err(error) => {
                all_done = false;
                eprintln!("Card {number}: {}", why(&error, &cards[number]));
            }
        }
    }
    Ok(all_done)
}

/// The kinds of card whose restart was only written, for want of such a card.
pub fn never_tried(chip: Chip, board: u16) -> Option<&'static str> {
    match chip {
        _ if galaxy::is_galaxy(board) => Some("a single card of a Galaxy"),
        Chip::Wormhole => Some("a Wormhole card"),
        Chip::Blackhole => None,
    }
}

pub fn untried(what: &str) -> String {
    format!(
        "Nothing was restarted. The restart of {what} was written from Tenstorrent's documents and never tried on a real \
         one. To do it anyway, save your work, because a mistake can stop the PC, and add --untried."
    )
}

/// The numbers of the cards that are meant. A target is a number, a bus ID or "all"; no target means all.
fn choose(targets: &[String], bus_ids: &[String]) -> Result<Vec<usize>, String> {
    let targets: Vec<&str> = targets.iter().flat_map(|text| text.split(',')).map(str::trim).filter(|t| !t.is_empty()).collect();
    if targets.is_empty() || targets.iter().all(|target| target.eq_ignore_ascii_case("all")) {
        return Ok((0..bus_ids.len()).collect());
    }
    let mut chosen = Vec::new();
    for target in targets {
        let number = target.strip_prefix("/dev/tenstorrent/").unwrap_or(target).parse::<usize>();
        let found = match number {
            Ok(number) => Some(number).filter(|number| *number < bus_ids.len()),
            Err(_) => bus_ids.iter().position(|id| id.eq_ignore_ascii_case(target)),
        };
        let have = || bus_ids.iter().enumerate().map(|(i, id)| format!("{i} ({id})")).collect::<Vec<_>>().join(", ");
        chosen.push(found.ok_or_else(|| format!("There is no card {target}. The cards are: {}", have()))?);
    }
    chosen.sort_unstable();
    chosen.dedup();
    Ok(chosen)
}

/// The times are those of `ttwind-info reset`, which were tried on a real card.
fn restart(start: impl Fn() -> io::Result<()>, finish: impl Fn() -> io::Result<()>, sleep: impl Fn(Duration)) -> io::Result<()> {
    start()?;
    // an earlier question would only see a card that has not gone yet
    sleep(Duration::from_secs(1));
    for _ in 0..150 {
        if finish().is_ok() {
            return Ok(());
        }
        sleep(Duration::from_millis(100));
    }
    finish().map_err(|error| match error.raw_os_error() {
        Some(code) if code as u32 == ERROR_BUSY => io::Error::other("The card did not react to the reset."),
        _ => error,
    })
}

pub fn why(error: &io::Error, card: &Card) -> String {
    match error.raw_os_error().unwrap_or(0) as u32 {
        ERROR_BUSY => {
            let users = card.watch().and_then(|card| card.read()).map(|reading| reading.processes).unwrap_or_default();
            let me = std::process::id();
            let users: Vec<String> = users
                .into_iter()
                .filter(|id| *id != me)
                .map(|id| {
                    let process = host::process(id);
                    format!("\n  {} {}", process.id, process.command)
                })
                .collect();
            format!("not restarted, because a program is using it. Close it and try again.{}", users.concat())
        }
        ERROR_NOT_SUPPORTED if card.chip == Chip::Blackhole => {
            "not restarted. The two chips of a p300 can only be restarted with the PC.".to_string()
        }
        _ => driver::explain(error),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;

    fn chosen(targets: &[&str]) -> Result<Vec<usize>, String> {
        let bus_ids = ["0000:02:00.0", "0000:0a:00.0", "0000:41:00.0"].map(String::from);
        choose(&targets.iter().map(|t| t.to_string()).collect::<Vec<_>>(), &bus_ids)
    }

    #[test]
    fn chooses_cards() {
        assert_eq!(chosen(&[]).unwrap(), [0, 1, 2]);
        assert_eq!(chosen(&["ALL"]).unwrap(), [0, 1, 2]);
        assert_eq!(chosen(&["2,0", "2"]).unwrap(), [0, 2]);
        assert_eq!(chosen(&["0000:0A:00.0"]).unwrap(), [1]);
        assert_eq!(chosen(&["/dev/tenstorrent/1"]).unwrap(), [1]);
        // never another card than the one that was asked for
        for wrong in ["3", "-1", "0000:03:00.0", "p150a"] {
            assert!(chosen(&["0", wrong]).unwrap_err().contains("1 (0000:0a:00.0)"));
        }
    }

    #[test]
    fn says_what_was_never_tried() {
        assert_eq!(never_tried(Chip::Blackhole, 0x40), None);
        assert!(never_tried(Chip::Wormhole, 0x18).is_some());
        assert!(never_tried(Chip::Blackhole, 0x47).unwrap().contains("Galaxy"));
        assert!(untried("a Wormhole card").contains("--untried"));
    }

    #[test]
    fn waits_for_the_card() {
        let busy = || io::Error::from_raw_os_error(ERROR_BUSY as i32);
        let slept = Cell::new(Duration::ZERO);
        let sleep = |time| slept.set(slept.get() + time);
        let asked = Cell::new(0);
        let comes_back = || {
            asked.set(asked.get() + 1);
            if asked.get() < 20 { Err(busy()) } else { Ok(()) }
        };
        restart(|| Ok(()), comes_back, sleep).unwrap();
        assert_eq!((asked.get(), slept.get()), (20, Duration::from_millis(2900)));

        assert!(restart(|| Ok(()), || Err(busy()), sleep).unwrap_err().to_string().contains("did not react"));
        // refused: nothing may follow
        assert!(restart(|| Err(busy()), || panic!("asked for the card"), |_| panic!("waited")).is_err());
    }
}
