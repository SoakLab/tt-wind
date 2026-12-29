// SPDX-License-Identifier: Apache-2.0
//! Galaxy servers: which card is on which tray, and a restart of all 32 cards at once.
//!
//! The server's board controller (BMC) restarts them, by a command of the maker. The numbers and the order are those of
//! tt-smi 6.8.2 (`constants.py`, `reset.py`). It sends the command with ipmitool; here Windows does, through its class
//! `Microsoft_IPMI`. Nobody has tried this on a real Galaxy.

use std::io;
use std::os::windows::process::CommandExt;
use std::process::Command;
use std::time::{Duration, Instant};

use windows_sys::Win32::Foundation::ERROR_BUSY;
use windows_sys::Win32::System::Threading::CREATE_NO_WINDOW;

use crate::driver::{Card, Chip, Place, Resetter};
use crate::reset;

const CARDS: usize = 32;
/// The first half of a card's PCI bus number is its tray's. Trays 1 to 4.
const WORMHOLE_TRAYS: [u8; 4] = [0xC0, 0x80, 0x00, 0x40];
const BLACKHOLE_TRAYS: [u8; 4] = [0x00, 0x40, 0xC0, 0x80];

/// How long the cards need at least, and how long all of them may take after that.
const CARDS_ARE_AWAY: Duration = Duration::from_secs(30);
const CARDS_MAY_TAKE: Duration = Duration::from_secs(100);

/// Prints "found", or "none: why".
const LOOK: &str = "$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
try {
    $bmc = @(Get-CimInstance -Namespace root/wmi -ClassName Microsoft_IPMI)
    if ($bmc.Count -ne 1) { throw ('Windows finds ' + $bmc.Count + ' of them') }
} catch { 'none: ' + $_.Exception.Message; exit }
";
const FOUND: &str = "'found'";
/// Prints "code: n", or "unknown: why". The last four bytes: all trays, all cards, without the PCIe retimers (which the
/// server's own disks may need), for 150 ms.
const RESTART: &str = "try {
    $answer = Invoke-CimMethod -InputObject $bmc[0] -MethodName RequestResponse -Arguments @{
        NetworkFunction = [byte]0x30; Lun = [byte]0; ResponderAddress = [byte]$bmc[0].BMCAddress; Command = [byte]0x8B
        RequestDataSize = [uint32]4; RequestData = [byte[]](0x0F, 0xFF, 0x03, 0x0F)
    }
    'code: ' + $answer.CompletionCode
} catch { 'unknown: ' + $_.Exception.Message }
";

/// What came of the command to the controller.
#[derive(Debug, PartialEq)]
enum Sent {
    Done,
    /// Certain that nothing happens now.
    Refused(String),
    /// It may still happen.
    Unknown(String),
}

/// `-glx_list_tray_to_device`
pub fn trays(cards: &[Card]) -> Result<String, String> {
    let places = places(cards)?;
    let galaxy = galaxy(cards, &places).ok_or("This is not a Galaxy, which alone has trays.")?;
    let mut lines = vec![format!("{:<6} {:<12} {}", "Tray", "Tray bus ID", "Cards")];
    for (tray, bus) in galaxy.iter().enumerate() {
        let on_it: Vec<String> = (0..places.len()).filter(|n| places[*n].bus & 0xF0 == *bus).map(|n| n.to_string()).collect();
        if !on_it.is_empty() {
            lines.push(format!("{:<6} {:<12} {}", tray + 1, format!("0x{bus:02x}"), on_it.join(",")));
        }
    }
    Ok(lines.join("\n"))
}

fn places(cards: &[Card]) -> Result<Vec<Place>, String> {
    let place = |(number, card): (usize, &Card)| {
        card.watch().and_then(|card| card.place()).map_err(|error| format!("Card {number}: {}", crate::driver::explain(&error)))
    };
    cards.iter().enumerate().map(place).collect()
}

pub fn is_galaxy(board: u16) -> bool {
    matches!(board, 0x35 | 0x47 | 0x202)
}

/// The buses of the trays if all cards are of the same Galaxy.
fn galaxy(cards: &[Card], places: &[Place]) -> Option<[u8; 4]> {
    let first = cards.first()?.chip;
    let same = cards.iter().all(|card| card.chip == first) && places.iter().all(|place| is_galaxy(place.board));
    same.then_some(if first == Chip::Wormhole { WORMHOLE_TRAYS } else { BLACKHOLE_TRAYS })
}

/// `-glx_reset`, and `-glx_reset_auto` with several tries. False when a card did not come back.
pub fn reset(cards: &[Card], tries: u32, untried: bool) -> Result<bool, String> {
    let places = places(cards)?;
    // The same command can mean anything to the controller of another maker's board.
    if galaxy(cards, &places).is_none() || cards.len() != CARDS {
        return Err(format!("Not restarted: this is not a Galaxy with all of its {CARDS} cards."));
    }
    if !untried {
        return Err(reset::untried("a Galaxy"));
    }
    if let Some(why) = controller(&[LOOK, FOUND])?.strip_prefix("none: ") {
        return Err(format!("Not restarted: Windows does not reach the server's board controller, see README.md. {why}"));
    }
    for number in 1..=tries {
        println!("Restarting all {CARDS} cards, this takes about two minutes ({number} of {tries}) ...");
        let opened = || cards.iter().map(Card::open).collect::<io::Result<Vec<Resetter>>>();
        let opened = opened().map_err(|error| crate::driver::explain(&error))?;
        let send = || controller(&[LOOK, RESTART]).map_or_else(Sent::Unknown, |answer| understand(&answer));
        let lost = restart(&opened, send, std::thread::sleep).map_err(|(card, error)| match card {
            Some(card) => format!("Card {card}: {}", reset::why(&error, &cards[card])),
            None => error.to_string(),
        })?;
        if lost.is_empty() {
            println!("Done. The first program that uses them waits for their Ethernet.");
            return Ok(true);
        }
        for (card, error) in lost {
            eprintln!("Card {card}: {}", crate::driver::explain(&error));
        }
    }
    Ok(false)
}

trait Prepare {
    fn make_ready(&self) -> io::Result<()>;
    fn cancel(&self) -> io::Result<()>;
    fn finish(&self) -> io::Result<()>;
}

impl Prepare for Resetter {
    fn make_ready(&self) -> io::Result<()> {
        Resetter::make_ready(self)
    }
    fn cancel(&self) -> io::Result<()> {
        Resetter::cancel(self)
    }
    fn finish(&self) -> io::Result<()> {
        Resetter::finish(self)
    }
}

type Failed = (Option<usize>, io::Error);

/// Everybody lets go of all cards, the controller restarts them, and they come back. An error means that nothing was
/// restarted; otherwise the cards that did not come back.
fn restart(cards: &[impl Prepare], send: impl Fn() -> Sent, sleep: impl Fn(Duration)) -> Result<Vec<(usize, io::Error)>, Failed> {
    let take_back = |count: usize| {
        for (number, card) in cards[..count].iter().enumerate() {
            if let Err(error) = card.cancel() {
                eprintln!("Card {number}: restart the PC to use it again. {error}");
            }
        }
    };
    for (number, card) in cards.iter().enumerate() {
        if let Err(error) = card.make_ready() {
            take_back(number);
            return Err((Some(number), error));
        }
    }
    match send() {
        Sent::Done => {}
        Sent::Refused(why) => {
            take_back(cards.len());
            return Err((None, io::Error::other(format!("Not restarted: {why}"))));
        }
        Sent::Unknown(why) => eprintln!("It is not certain that the board controller does it: {why}"),
    }
    sleep(CARDS_ARE_AWAY);
    let start = Instant::now();
    let mut slept = Duration::ZERO; // in a test nobody sleeps
    let mut lost = Vec::new();
    for (number, card) in cards.iter().enumerate() {
        loop {
            match card.finish() {
                Ok(()) => break,
                Err(error) if slept.max(start.elapsed()) >= CARDS_MAY_TAKE => {
                    let busy = error.raw_os_error() == Some(ERROR_BUSY as i32);
                    lost.push((number, if busy { io::Error::other("The card did not react to the reset.") } else { error }));
                    break;
                }
                Err(_) => {
                    sleep(Duration::from_millis(500));
                    slept += Duration::from_millis(500);
                }
            }
        }
    }
    Ok(lost)
}

/// Runs parts of the script and returns the last line that it prints.
fn controller(script: &[&str]) -> Result<String, String> {
    let windows = std::env::var_os("SystemRoot").ok_or("Windows does not say where it is.")?;
    let shell = std::path::Path::new(&windows).join(r"System32\WindowsPowerShell\v1.0\powershell.exe");
    let output = Command::new(shell)
        .args(["-NoProfile", "-NonInteractive", "-Command", &script.concat()])
        .creation_flags(CREATE_NO_WINDOW)
        .output()
        .map_err(|error| format!("PowerShell: {error}"))?;
    let text = String::from_utf8_lossy(&output.stdout);
    let last = text.lines().map(str::trim).rfind(|line| !line.is_empty());
    last.map(String::from).ok_or_else(|| format!("PowerShell said nothing ({})", output.status))
}

fn understand(answer: &str) -> Sent {
    let refused = |why: &str| Sent::Refused(format!("the server's board controller refuses the command ({why})."));
    match answer.strip_prefix("code: ").and_then(|code| code.parse::<u8>().ok()) {
        Some(0) => Sent::Done,
        // The names are those of ipmitool (`ipmi_strings.c`). Others, like "timeout", do not say that nothing happened.
        Some(0xC1) => refused("0xC1, invalid command"),
        Some(0xC9) => refused("0xC9, parameter out of range: its firmware has to be 0.05.22 or newer"),
        Some(0xD4) => refused("0xD4, insufficient privilege level"),
        Some(code) => Sent::Unknown(format!("it answered 0x{code:02X}")),
        None if answer.starts_with("none: ") => Sent::Refused(answer["none: ".len()..].into()),
        None => Sent::Unknown(answer.into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::{Cell, RefCell};

    /// Writes down what happens to the cards.
    struct Fake<'a> {
        number: usize,
        log: &'a RefCell<Vec<String>>,
        in_use: bool,
        /// How often it is asked before it is back.
        away: Cell<u32>,
    }

    impl Prepare for Fake<'_> {
        fn make_ready(&self) -> io::Result<()> {
            if self.in_use {
                return Err(io::Error::from_raw_os_error(ERROR_BUSY as i32));
            }
            self.log.borrow_mut().push(format!("ready {}", self.number));
            Ok(())
        }
        fn cancel(&self) -> io::Result<()> {
            self.log.borrow_mut().push(format!("cancel {}", self.number));
            Ok(())
        }
        fn finish(&self) -> io::Result<()> {
            if self.away.get() > 0 {
                self.away.set(self.away.get() - 1);
                return Err(io::Error::from_raw_os_error(ERROR_BUSY as i32));
            }
            self.log.borrow_mut().push(format!("back {}", self.number));
            Ok(())
        }
    }

    fn try_it(in_use: Option<usize>, away: [u32; 3], sent: fn() -> Sent) -> (Result<Vec<usize>, Option<usize>>, String) {
        let log = RefCell::new(Vec::new());
        let card = |number: usize| Fake { number, log: &log, in_use: in_use == Some(number), away: Cell::new(away[number]) };
        let cards = [card(0), card(1), card(2)];
        let send = || {
            log.borrow_mut().push("send".into());
            sent()
        };
        let result = restart(&cards, send, |_| {});
        let result = result.map(|lost| lost.iter().map(|card| card.0).collect()).map_err(|error| error.0);
        (result, log.into_inner().join(", "))
    }

    #[test]
    fn restarts_all_cards_or_none() {
        let all = "ready 0, ready 1, ready 2, send";
        assert_eq!(try_it(None, [0, 9, 2], || Sent::Done), (Ok(vec![]), format!("{all}, back 0, back 1, back 2")));
        assert_eq!(try_it(None, [0, 9999, 0], || Sent::Done), (Ok(vec![1]), format!("{all}, back 0, back 2")));
        // a card in use: the others go on as before, and nothing is sent
        assert_eq!(try_it(Some(2), [0; 3], || panic!("sent")), (Err(Some(2)), "ready 0, ready 1, cancel 0, cancel 1".into()));
        let refused = || Sent::Refused(String::new());
        assert_eq!(try_it(None, [0; 3], refused), (Err(None), format!("{all}, cancel 0, cancel 1, cancel 2")));
        // it may come yet, so nobody touches the cards
        let unknown = || Sent::Unknown(String::new());
        assert_eq!(try_it(None, [1; 3], unknown), (Ok(vec![]), format!("{all}, back 0, back 1, back 2")));
    }

    #[test]
    fn understands_the_controller() {
        assert_eq!(understand("code: 0"), Sent::Done);
        assert!(matches!(understand("code: 201"), Sent::Refused(why) if why.contains("0.05.22")));
        assert!(matches!(understand("none: access denied"), Sent::Refused(why) if why == "access denied"));
        for unknown in ["code: 195", "code: ", "code: 300", "unknown: broken", "", "found"] {
            assert!(matches!(understand(unknown), Sent::Unknown(_)), "{unknown}");
        }
    }

    #[test]
    fn knows_a_galaxy() {
        let cards = |chip| vec![Card::made_up(chip), Card::made_up(chip)];
        let place = |board| Place { bus_id: String::new(), bus: 0, board };
        assert_eq!(galaxy(&cards(Chip::Wormhole), &[place(0x35), place(0x35)]), Some(WORMHOLE_TRAYS));
        assert_eq!(galaxy(&cards(Chip::Blackhole), &[place(0x47), place(0x202)]), Some(BLACKHOLE_TRAYS));
        assert_eq!(galaxy(&cards(Chip::Blackhole), &[place(0x47), place(0x40)]), None);
        assert_eq!(galaxy(&[], &[]), None);
    }
}
