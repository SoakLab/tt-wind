// SPDX-License-Identifier: Apache-2.0
//! The JSON of `tt-smi -s`: the names and forms of tt-smi 6.8.2, and `tt_wind` for what only this driver knows.

use serde::Serialize;
use serde_json::{Map, Value, json};

use crate::driver::{Chip, Reading};
use crate::host::{Host, Process};
use crate::status::{self, Channel, Check, Level, Status};
use crate::tags;

/// A card, or where it is and why it does not answer.
pub type Answer = Result<Reading, (String, String)>;

pub fn snapshot(host: &Host, driver: &str, time: [u16; 7], cards: &[Answer], processes: &[(usize, Process)]) -> Value {
    let [year, month, day, hour, minute, second, millisecond] = time;
    json!({
        "time": format!("{year}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}.{millisecond:03}000"),
        "host_info": {
            "OS": "Windows",
            "Distro": host.windows,
            "Kernel": host.release,
            "Hostname": host.name,
            "Platform": "AMD64",
            "Python": "not used",
            "Memory": host.memory,
            "Driver": format!("TT-KMD {driver}"),
        },
        "host_sw_vers": {
            "tt_smi": env!("CARGO_PKG_VERSION"),
            "pyluwen": "not used",
            "tt_umd": "not used",
        },
        "device_info": cards.iter().map(card).collect::<Vec<_>>(),
        "processes": processes.iter().map(|(card, process)| json!({
            "pid": process.id,
            "user": process.user,
            "device": card,
            "cmdline": process.command,
        })).collect::<Vec<_>>(),
    })
}

pub fn card(answer: &Answer) -> Value {
    let reading = match answer {
        Ok(reading) => reading,
        Err((bus_id, problem)) => return json!({ "board_info": { "bus_id": bus_id }, "error": problem }),
    };
    let status = Status::of(reading);
    let (limits, firmware) = (&status.limits, &status.firmware);
    json!({
        "smbus_telem": telemetry(reading),
        "board_info": {
            "bus_id": reading.bus_id,
            "board_type": status.board_type,
            "board_id": or_na(status.board_id.map(|id| format!("{id:016x}"))),
            "coords": "N/A",
            "dram_status": status.memory_works,
            "dram_speed": or_na(status.memory_speed.clone()),
            "pcie_speed": reading.link.speed,
            "pcie_width": reading.link.width,
        },
        "telemetry": {
            "voltage": or_na(status.volts.map(|value| format!("{value:4.2}"))),
            "current": or_na(status.amperes.map(one_decimal)),
            "power": or_na(status.core_watts.map(one_decimal)),
            "board_power": or_na(status.board_watts.map(one_decimal)),
            "aiclk": or_na(status.clock.map(|value| format!("{value:4}"))),
            "asic_temperature": or_na(status.celsius.map(|value| format!("{value:4.1}"))),
            "fan_speed": or_na(status.fan_rpm),
            "heartbeat": or_na(status.heartbeat),
        },
        "gddr_telemetry": {
            "speed": or_na(status.memory_speed.clone()),
            "max_temp": or_na(status.memory_celsius),
            "enabled_mask": or_na(status.channels_enabled.map(|mask| format!("{mask:#x}"))),
            "channels": status.channels.iter().enumerate().map(channel).collect::<Vec<_>>(),
        },
        "firmwares": {
            "fw_bundle_version": or_na(firmware.bundle.clone()),
            "tt_flash_version": or_na(firmware.flash_tool.clone()),
            "cm_fw": or_na(firmware.manager.clone()),
            "cm_fw_date": or_na(firmware.manager_date.clone()), // Blackhole firmware has none
            "eth_fw": or_na(firmware.ethernet.clone()),
            "dm_bl_fw": or_na(firmware.board_boot.clone()),
            "dm_app_fw": or_na(firmware.board.clone()),
            "gddr_fw": or_na(firmware.memory.clone()),
        },
        "limits": {
            "vdd_min": or_zero(limits.volts_min > 0.0, format!("{:4.2}", limits.volts_min)),
            "vdd_max": or_zero(limits.volts_max > 0.0, format!("{:4.2}", limits.volts_max)),
            "tdp_limit": or_zero(limits.core_watts > 0, format!("{:3}", limits.core_watts)),
            "tdc_limit": or_zero(limits.amperes > 0, format!("{:3}", limits.amperes)),
            "asic_fmax": or_zero(limits.clock > 0, format!("{:4}", limits.clock)),
            "therm_trip_l1_limit": or_zero(limits.slow_down_celsius > 0, format!("{:2}", limits.slow_down_celsius)),
            "thm_limit": or_zero(limits.shut_down_celsius > 0, format!("{:2}", limits.shut_down_celsius)),
            "bus_peak_limit": 0,
            "fan_rpm_limit": 0,
            "board_power_limit": or_zero(limits.board_watts > 0, format!("{:3}", limits.board_watts)),
        },
        "tt_wind": {
            "chip": match reading.chip {
                Chip::Blackhole => "Blackhole",
                Chip::Wormhole => "Wormhole",
            },
            "at_rest": reading.at_rest,
            "load_percent": reading.usage.map(|usage| f64::from(usage.busy_per_mille) / 10.0),
            "memory_used_bytes": reading.usage.map(|usage| usage.memory_used),
            "memory_bytes": status.memory_bytes,
            "max_pcie_speed": reading.link.max_speed,
            "max_pcie_width": reading.link.max_width,
            "tensix_cores": status.cores,
            "overheated_count": status.overheated,
            "health": status::health(reading.link, &status).iter().map(|finding| json!({
                "result": match finding.level {
                    Level::Good => "ok",
                    Level::Note => "note",
                    Level::Problem => "problem",
                },
                "what": finding.what,
                "text": finding.text,
            })).collect::<Vec<_>>(),
        },
    })
}

fn telemetry(reading: &Reading) -> Value {
    let mut numbers: Vec<u32> = reading.telemetry.iter().map(|entry| entry.0).chain(tags::ALWAYS_NAMED).collect();
    numbers.sort_unstable();
    numbers.dedup();
    let entry = |number: u32| (tags::name(number), json!(crate::status::tag(reading, number).map(|value| format!("{value:#x}"))));
    Value::Object(numbers.into_iter().map(entry).collect::<Map<_, _>>())
}

fn channel((number, channel): (usize, &Channel)) -> Value {
    let word = |check| match check {
        Check::Pass => "pass",
        Check::Fail => "fail",
        Check::NotRun => "n/a",
    };
    json!({
        "channel": number,
        "harvested": !channel.enabled,
        "enabled": channel.enabled,
        "training": word(channel.training),
        "bist": word(channel.bist),
        "temp_top": or_na(channel.temperature_top),
        "temp_bottom": or_na(channel.temperature_bottom),
        "corr_rd": or_na(channel.corrected_reads),
        "corr_wr": or_na(channel.corrected_writes),
        "uncorr_rd": or_na(channel.uncorrected_reads),
        "uncorr_wr": or_na(channel.uncorrected_writes),
    })
}

fn one_decimal(value: u32) -> String {
    format!("{:5.1}", f64::from(value))
}

fn or_na(value: Option<impl ToString>) -> String {
    value.map_or_else(|| "N/A".to_string(), |value| value.to_string())
}

/// tt-smi writes a limit that it does not know as the number 0, all others as text.
fn or_zero(known: bool, text: String) -> Value {
    if known { json!(text) } else { json!(0) }
}

/// Indented by four spaces, as tt-smi does it.
pub fn to_text(value: &Value) -> String {
    let mut text = Vec::new();
    let format = serde_json::ser::PrettyFormatter::with_indent(b"    ");
    value.serialize(&mut serde_json::Serializer::with_formatter(&mut text, format)).expect("JSON can be written to memory");
    String::from_utf8(text).expect("JSON is UTF-8")
}

#[cfg(test)]
mod tests {
    use super::*;

    /// `tests/cases.json` holds telemetry and what tt-smi 6.8.2 made of it (`tests/make_cases.py`).
    #[test]
    fn same_as_tt_smi() {
        let cases: Value = serde_json::from_str(include_str!("../tests/cases.json")).unwrap();
        for case in cases.as_array().unwrap() {
            let telemetry = case["telemetry"].as_array().unwrap().iter();
            let number = |value: &Value| value.as_u64().unwrap() as u32;
            let reading =
                Reading { telemetry: telemetry.map(|e| (number(&e[0]), number(&e[1]))).collect(), ..Reading::default() };
            let ours = card(&Ok(reading));
            for (part, theirs) in case["tt_smi"].as_object().unwrap() {
                for (name, theirs) in theirs.as_object().unwrap() {
                    assert_eq!(&ours[part][name], theirs, "{}: {part}.{name}", case["name"]);
                }
            }
        }
        assert!(cases.as_array().unwrap().len() >= 5);
    }

    #[test]
    fn a_card_that_does_not_answer_keeps_its_place() {
        let host = Host { windows: String::new(), release: "11", name: String::new(), memory: String::new() };
        let silent = Err(("0000:02:00.0".to_string(), "not ready".to_string()));
        let user = Process { id: 8, user: "me".into(), command: "a.exe".into() };
        let all = snapshot(&host, "1.2.3.4", [2026, 1, 2, 3, 4, 5, 6], &[silent, Ok(Reading::default())], &[(1, user)]);
        assert_eq!(all["time"], "2026-01-02T03:04:05.006000");
        assert_eq!(all["device_info"][0]["error"], "not ready");
        assert_eq!(all["device_info"][1]["telemetry"]["voltage"], "N/A");
        assert_eq!(all["processes"][0]["device"], 1);
        assert!(to_text(&all).starts_with("{\n    \"time\""));
    }
}
