// SPDX-License-Identifier: Apache-2.0
//! Turns the firmware's numbers into what people read. The rules are those of tt-smi 6.8.2
//! (`backend.py`, `utils.py`); `tests/cases.json` holds its answers to compare with.
//!
//! For Wormhole they come from Tenstorrent's documents (tt-isa-documentation, `WormholeB0/ARCTile/Telemetry.md`), for
//! the firmware since 18.4, whose table is like that of Blackhole. tt-smi 6.8.2 still reads the older one there.

use crate::driver::{Chip, Link, Reading};
use crate::tags::*;

const GDDR_CHANNELS: u32 = 8;
/// Wormhole: 12 channels of 1 GiB, two of which share a controller and an entry, `WormholeB0/DRAMTile/README.md`.
const WORMHOLE_CHANNELS: u32 = 6;
const WORMHOLE_CHANNEL_BYTES: u64 = 2 << 30;
/// From this firmware on, DDR_STATUS also has the memory's self-test (BIST) of each channel.
const FIRMWARE_WITH_BIST: u32 = 0x1307_0000; // 19.7
/// What programs can use of each channel's 4 GiB, see docs/contract.md.
const CHANNEL_BYTES: u64 = 4_278_190_080;
/// ENABLED_TENSIX_COL has a bit for each column of ten cores, see docs/contract.md.
const CORES_IN_A_COLUMN: u32 = 10;
/// On Wormhole it is rows that a chip can lack, `WormholeB0/NoC/Coordinates.md`.
const WORMHOLE_CORES_IN_A_ROW: u32 = 8;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Check {
    Pass,
    Fail,
    NotRun,
}

#[derive(Clone, Debug)]
pub struct Channel {
    pub enabled: bool,
    pub training: Check,
    pub bist: Check,
    pub temperature_top: Option<u32>,
    pub temperature_bottom: Option<u32>,
    pub corrected_reads: Option<u32>,
    pub corrected_writes: Option<u32>,
    pub uncorrected_reads: Option<u32>,
    pub uncorrected_writes: Option<u32>,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Level {
    Good,
    /// Worth knowing, but the card works.
    Note,
    Problem,
}

/// One line of the health page.
#[derive(Clone, Debug, PartialEq)]
pub struct Finding {
    pub level: Level,
    pub what: &'static str,
    pub text: String,
}

/// Limits of 0 are not known.
#[derive(Clone, Debug, Default)]
pub struct Limits {
    pub volts_min: f64,
    pub volts_max: f64,
    pub core_watts: u32,
    pub amperes: u32,
    pub clock: u32,
    pub slow_down_celsius: u32,
    pub shut_down_celsius: u32,
    pub board_watts: u32,
}

/// None: the firmware does not say.
#[derive(Clone, Debug)]
pub struct Status {
    pub board_type: &'static str,
    pub board_id: Option<u64>,
    pub volts: Option<f64>,
    pub amperes: Option<u32>,
    pub core_watts: Option<u32>,
    pub board_watts: Option<u32>,
    pub clock: Option<u32>,
    pub celsius: Option<f64>,
    pub memory_celsius: Option<u32>,
    pub fan_rpm: Option<u32>,
    /// Goes up by about two in a second. On Wormhole the unit is not documented, so it is as the firmware counts.
    pub heartbeat: Option<u32>,
    pub limits: Limits,
    pub memory_works: bool,
    pub memory_speed: Option<String>,
    pub channels_enabled: Option<u32>,
    pub channels: Vec<Channel>,
    pub memory_bytes: u64,
    /// Tensix cores that programs can use.
    pub cores: Option<u32>,
    /// How often the card switched itself off because of heat.
    pub overheated: Option<u32>,
    /// A bit for each memory channel whose controller no longer answers.
    pub silent_memory: Option<u32>,
    pub firmware: Firmware,
}

#[derive(Clone, Debug)]
pub struct Firmware {
    pub bundle: Option<String>,
    pub flash_tool: Option<String>,
    pub manager: Option<String>,
    /// Only Wormhole has it.
    pub manager_date: Option<String>,
    pub ethernet: Option<String>,
    pub board_boot: Option<String>,
    pub board: Option<String>,
    pub memory: Option<String>,
}

pub fn tag(reading: &Reading, tag: u32) -> Option<u32> {
    reading.telemetry.iter().find(|entry| entry.0 == tag).map(|entry| entry.1)
}

impl Status {
    pub fn of(reading: &Reading) -> Status {
        let raw = |number| tag(reading, number);
        // all ones means that the firmware could not measure it
        let measured = |number| raw(number).filter(|value| *value != u32::MAX);
        let limit = |number| measured(number).unwrap_or(0);
        let four_parts = |number| raw(number).map(|value| version(value, [24, 16, 8, 0]));

        let wormhole = reading.chip == Chip::Wormhole;
        let voltages = limit(VDD_LIMITS);
        let has_bist = !wormhole && raw(FLASH_BUNDLE_VERSION).is_some_and(|bundle| bundle >= FIRMWARE_WITH_BIST);
        let channels = channels(reading, has_bist);
        let channel_bytes = if wormhole { WORMHOLE_CHANNEL_BYTES } else { CHANNEL_BYTES };
        let (enabled, of_each) = match wormhole {
            true => (ENABLED_TENSIX_ROW, WORMHOLE_CORES_IN_A_ROW),
            false => (ENABLED_TENSIX_COL, CORES_IN_A_COLUMN),
        };
        let board_id = match (raw(BOARD_ID_HIGH), raw(BOARD_ID_LOW)) {
            (Some(high), Some(low)) => Some(u64::from(high) << 32 | u64::from(low)),
            _ => None,
        };
        Status {
            board_type: board_id.map_or("N/A", board_type),
            board_id,
            volts: measured(VCORE).map(|millivolts| f64::from(millivolts) / 1000.0),
            amperes: measured(TDC).map(|value| value & 0xFFFF),
            core_watts: measured(TDP).map(|value| value & 0xFFFF),
            board_watts: measured(INPUT_POWER),
            clock: measured(AICLK).map(|value| value & 0xFFFF),
            celsius: measured(ASIC_TEMPERATURE).map(|value| f64::from(value as i32) / 65536.0),
            memory_celsius: measured(MAX_GDDR_TEMP),
            fan_rpm: measured(FAN_RPM).map(|value| value & 0xFFFF),
            heartbeat: raw(TIMER_HEARTBEAT).map(|value| if wormhole { value } else { value / 6 }),
            limits: Limits {
                volts_min: f64::from(voltages & 0xFFFF) / 1000.0,
                volts_max: f64::from(voltages >> 16) / 1000.0,
                core_watts: limit(TDP_LIMIT_MAX),
                amperes: limit(TDC_LIMIT_MAX),
                clock: limit(AICLK_LIMIT_MAX),
                slow_down_celsius: limit(THM_LIMIT_THROTTLE),
                shut_down_celsius: limit(THM_LIMIT_SHUTDOWN),
                board_watts: limit(BOARD_POWER_LIMIT),
            },
            memory_works: raw(DDR_STATUS).is_some_and(|status| match wormhole {
                true => status == 0x555,
                false => memory_works(status, has_bist),
            }),
            memory_speed: raw(DDR_SPEED).map(|speed| match speed % 1000 {
                0 => format!("{}G", speed / 1000),
                _ => speed.to_string(),
            }),
            channels_enabled: raw(ENABLED_GDDR),
            memory_bytes: channels.iter().filter(|channel| channel.enabled).count() as u64 * channel_bytes,
            channels,
            cores: raw(enabled).map(|mask| mask.count_ones() * of_each),
            overheated: raw(THERM_TRIP_COUNT),
            silent_memory: raw(GDDR_MRISC_UNRESPONSIVE).filter(|_| !wormhole),
            firmware: Firmware {
                bundle: four_parts(FLASH_BUNDLE_VERSION),
                flash_tool: four_parts(TT_FLASH_VERSION),
                manager: four_parts(CM_FW_VERSION),
                manager_date: raw(FW_BUILD_DATE).filter(|_| wormhole).and_then(date),
                ethernet: raw(ETH_FW_VERSION).map(|value| match wormhole {
                    true => format!("{}.{}.{}", value >> 16 & 0xFF, value >> 12 & 0xF, value & 0xFFF),
                    false => version(value, [16, 8, 0]),
                }),
                board_boot: four_parts(DM_BL_FW_VERSION),
                board: four_parts(DM_APP_FW_VERSION),
                memory: raw(GDDR_FW_VERSION)
                    .filter(|value| *value != 0 && *value != u32::MAX && !wormhole) // there it is a clock
                    .map(|value| format!("{}.{}", value >> 16, value & 0xFFFF)),
            },
        }
    }
}

/// Looks for problems by the rules of `ttwind-info check`, as far as that goes without waking the card.
/// What the firmware does not report is left out.
pub fn health(link: Link, status: &Status) -> Vec<Finding> {
    let mut findings = Vec::new();
    let mut add = |level, what, text| findings.push(Finding { level, what, text });
    let bad = |problem| if problem { Level::Problem } else { Level::Good };

    let slot = format!("Gen{} x{}", link.speed, link.width);
    if link.speed < link.max_speed || link.width < link.max_width {
        let best = format!("the card can do Gen{} x{}", link.max_speed, link.max_width);
        add(Level::Note, "Slot", format!("{slot}; {best}"));
    } else {
        add(Level::Good, "Slot", slot);
    }

    let text = if status.memory_works { "all chips started well" } else { "chips did not start well, see page 3" };
    add(bad(!status.memory_works), "Memory start", text.into());

    let used = || status.channels.iter().filter(|channel| channel.enabled);
    let counted = used().any(|channel| channel.uncorrected_reads.is_some() || channel.corrected_reads.is_some());
    let lost: u32 = used().flat_map(|c| [c.uncorrected_reads, c.uncorrected_writes]).flatten().sum();
    let fixed: u32 = used().flat_map(|c| [c.corrected_reads, c.corrected_writes]).flatten().sum();
    if counted {
        let harm = if lost > 0 { "DATA WAS WRONG at least once" } else { "none that did harm" };
        add(bad(lost > 0), "Memory errors", format!("{harm}; {fixed} fixed"));
    }

    if let Some(silent) = status.silent_memory {
        let numbers: Vec<String> = (0..32).filter(|bit| silent >> bit & 1 == 1).map(|bit| bit.to_string()).collect();
        let text = match numbers.is_empty() {
            true => "all answer".into(),
            false => format!("no answer from {}. Switch the PC off and on", numbers.join(", ")),
        };
        add(bad(silent != 0), "Memory control", text);
    }
    if let Some(celsius) = status.celsius {
        let limits = &status.limits;
        let mut text = format!("{celsius:.0} C");
        if limits.slow_down_celsius > 0 {
            text += &format!(", slows down at {} C", limits.slow_down_celsius);
        }
        if limits.shut_down_celsius > 0 {
            text += &format!(", switches off at {} C", limits.shut_down_celsius);
        }
        let hot = limits.slow_down_celsius > 0 && celsius >= limits.slow_down_celsius.into();
        add(bad(hot), "Temperature", text);
    }
    if let Some(times) = status.overheated {
        add(bad(times > 0), "Overheated", format!("{times} times"));
    }
    findings
}

/// A version whose parts are bytes, each found at one of the shifts.
fn version<const N: usize>(value: u32, shifts: [u32; N]) -> String {
    shifts.map(|shift| (value >> shift & 0xFF).to_string()).join(".")
}

/// 0xYMDDHHMM, counted from 2020.
fn date(value: u32) -> Option<String> {
    let known = value != 0 && value != u32::MAX;
    known.then(|| format!("{}-{:02}-{:02}", 2020 + (value >> 28), value >> 24 & 0xF, value >> 16 & 0xFF))
}

/// Two bits of DDR_STATUS: done and failed.
fn check(status: u32, shift: u32) -> Check {
    match status >> shift & 3 {
        0 => Check::NotRun,
        1 => Check::Pass,
        _ => Check::Fail,
    }
}

fn channels(reading: &Reading, has_bist: bool) -> Vec<Channel> {
    let mask = tag(reading, ENABLED_GDDR).unwrap_or(u32::MAX);
    let status = tag(reading, DDR_STATUS);
    let uncorrected = tag(reading, GDDR_UNCORR_ERRS);
    let one = |channel: u32| {
        let training = status.map_or(Check::NotRun, |status| check(status, 2 * channel));
        let bist = status.filter(|_| has_bist).map_or(Check::NotRun, |status| check(status, 16 + 2 * channel));
        let never_started = status.is_some() && has_bist && training == Check::NotRun && bist == Check::NotRun;
        let enabled = mask >> channel & 1 == 1 && !never_started;
        // one tag for two channels, with two bytes for each
        let byte = |first_tag: u32, byte: u32| {
            tag(reading, first_tag + channel / 2).filter(|_| enabled).map(|pair| pair >> (16 * (channel % 2) + 8 * byte) & 0xFF)
        };
        let bit = |bit: u32| uncorrected.filter(|_| enabled).map(|bits| bits >> (2 * channel + bit) & 1);
        Channel {
            enabled,
            training,
            bist,
            temperature_bottom: byte(GDDR_0_1_TEMP, 0),
            temperature_top: byte(GDDR_0_1_TEMP, 1),
            corrected_reads: byte(GDDR_0_1_CORR_ERRS, 0),
            corrected_writes: byte(GDDR_0_1_CORR_ERRS, 1),
            uncorrected_reads: bit(0),
            uncorrected_writes: bit(1),
        }
    };
    let count = if reading.chip == Chip::Wormhole { WORMHOLE_CHANNELS } else { GDDR_CHANNELS };
    (0..count).map(one).collect()
}

/// All channels passed. With the newer firmware one may be left out, as on a p100a.
fn memory_works(status: u32, has_bist: bool) -> bool {
    if !has_bist {
        return status == 0x5555;
    }
    let results = (0..GDDR_CHANNELS).map(|channel| (check(status, 2 * channel), check(status, 16 + 2 * channel)));
    let (passed, others): (Vec<_>, Vec<_>) = results.partition(|result| *result == (Check::Pass, Check::Pass));
    let left_out = others.iter().filter(|result| **result == (Check::NotRun, Check::NotRun)).count();
    passed.len() + left_out == GDDR_CHANNELS as usize && left_out <= 1
}

/// The board's part number is in its id.
fn board_type(id: u64) -> &'static str {
    board_name((id >> 36 & 0xFFFFF) as u32)
}

pub fn board_name(part: u32) -> &'static str {
    match part {
        0x08 => "nb_cb",
        0x0B => "wh_4u",
        0x14 => "n300",
        0x18 => "n150",
        0x35 => "tt-galaxy-wh",
        0x36 => "bh-scrappy",
        0x40 => "p150a",
        0x41 => "p150b",
        0x42 => "p150c",
        0x43 => "p100a",
        0x44 => "p300b",
        0x45 => "p300a",
        0x46 => "p300c",
        0x47 | 0x202 => "tt-galaxy-bh",
        _ => "N/A",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn problems(link: Link, extra: &[(u32, u32)]) -> Vec<&'static str> {
        let mut telemetry = extra.to_vec();
        telemetry.extend([(DDR_STATUS, 0x5555_5555), (FLASH_BUNDLE_VERSION, 0x1312_0000), (ENABLED_GDDR, 0xFF)]);
        telemetry.extend([(THM_LIMIT_THROTTLE, 90), (ASIC_TEMPERATURE, 60 << 16), (GDDR_UNCORR_ERRS, 0)]);
        // the first entry of a tag counts
        let status = Status::of(&Reading { telemetry, ..Reading::default() });
        health(link, &status).into_iter().filter(|finding| finding.level != Level::Good).map(|finding| finding.what).collect()
    }

    #[test]
    fn finds_each_problem() {
        let best = Link { speed: 5, width: 16, max_speed: 5, max_width: 16 };
        assert!(problems(best, &[(THERM_TRIP_COUNT, 0), (GDDR_MRISC_UNRESPONSIVE, 0)]).is_empty());
        assert_eq!(problems(Link { width: 4, ..best }, &[]), ["Slot"]);
        assert_eq!(problems(best, &[(DDR_STATUS, 0x5555_5556)]), ["Memory start"]);
        assert_eq!(problems(best, &[(GDDR_UNCORR_ERRS, 1)]), ["Memory errors"]);
        assert_eq!(problems(best, &[(GDDR_MRISC_UNRESPONSIVE, 4)]), ["Memory control"]);
        assert_eq!(problems(best, &[(ASIC_TEMPERATURE, 90 << 16)]), ["Temperature"]);
        assert_eq!(problems(best, &[(THERM_TRIP_COUNT, 1)]), ["Overheated"]);
    }

    /// The example of a card in tt-isa-documentation, `WormholeB0/ARCTile/Telemetry.md`, with what it says there.
    #[test]
    fn understands_wormhole() {
        let mut telemetry = vec![
            (BOARD_ID_HIGH, 0x01000145),
            (BOARD_ID_LOW, 0x117320ED),
            (VCORE, 0x31B),
            (VDD_LIMITS, 0x03E8_0320),
            (TDP, 15),
            (TDP_LIMIT_MAX, 85),
            (TDC, 19),
            (TDC_LIMIT_MAX, 160),
            (ASIC_TEMPERATURE, 0x0035_8000),
            (THM_LIMIT_THROTTLE, 75),
            (THM_LIMIT_SHUTDOWN, 83),
            (31, u32::MAX),
            (AICLK, 500),
            (AICLK_LIMIT_MAX, 1000),
            (GDDR_FW_VERSION, 0x384), // AXICLK
            (DDR_STATUS, 0x555),
            (DDR_SPEED, 12000),
            (FLASH_BUNDLE_VERSION, 0x1205_0000),
            (ETH_FW_VERSION, 0x0006_F000),
            (CM_FW_VERSION, 0x0221_0100),
            (FW_BUILD_DATE, 0x5602_0D27),
            (DM_BL_FW_VERSION, 0x8102_0000),
            (DM_APP_FW_VERSION, 0x0509_0000),
            (TT_FLASH_VERSION, 0x0003_0303),
        ];
        let status = |telemetry: &[(u32, u32)]| {
            Status::of(&Reading { chip: Chip::Wormhole, telemetry: telemetry.to_vec(), ..Reading::default() })
        };
        let known = status(&telemetry);
        assert_eq!((known.board_type, known.board_id), ("n300", Some(0x01000145_117320ED)));
        assert_eq!((known.volts, known.limits.volts_min, known.limits.volts_max), (Some(0.795), 0.8, 1.0));
        assert_eq!((known.core_watts, known.limits.core_watts), (Some(15), 85));
        assert_eq!((known.amperes, known.limits.amperes), (Some(19), 160));
        assert_eq!((known.celsius, known.limits.slow_down_celsius, known.limits.shut_down_celsius), (Some(53.5), 75, 83));
        assert_eq!((known.clock, known.limits.clock, known.fan_rpm), (Some(500), 1000, None));
        assert_eq!((known.memory_works, known.memory_speed.as_deref(), known.memory_bytes), (true, Some("12G"), 12 << 30));
        assert_eq!((known.cores, known.board_watts, known.channels.len()), (None, None, 6));
        let firmware = &known.firmware;
        assert_eq!((firmware.bundle.as_deref(), firmware.ethernet.as_deref()), (Some("18.5.0.0"), Some("6.15.0")));
        assert_eq!((firmware.manager.as_deref(), firmware.manager_date.as_deref()), (Some("2.33.1.0"), Some("2025-06-02")));
        assert_eq!((firmware.board_boot.as_deref(), firmware.board.as_deref()), (Some("129.2.0.0"), Some("5.9.0.0")));
        assert_eq!((firmware.flash_tool.as_deref(), firmware.memory.as_deref()), (Some("0.3.3.3"), None));

        // the memory's errors are not reported, so nothing is said about them
        let what = |status: &Status| health(Link::default(), status).iter().map(|finding| finding.what).collect::<Vec<_>>();
        assert_eq!(what(&known), ["Slot", "Memory start", "Temperature"]);

        telemetry.retain(|entry| entry.0 != DDR_STATUS);
        telemetry.extend([(DDR_STATUS, 0x595), (ENABLED_TENSIX_ROW, 0x3BE)]);
        let failed = status(&telemetry);
        assert_eq!((failed.memory_works, failed.channels[3].training, failed.cores), (false, Check::Fail, Some(64)));
    }

    #[test]
    fn counts_cores() {
        let cores = |columns| Status::of(&Reading { telemetry: vec![(ENABLED_TENSIX_COL, columns)], ..Reading::default() }).cores;
        assert_eq!((cores(0xFFF), cores(0x3FFF)), (Some(120), Some(140)));
    }
}
