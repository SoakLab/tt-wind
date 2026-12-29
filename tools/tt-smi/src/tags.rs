// SPDX-License-Identifier: Apache-2.0
//! The firmware's telemetry numbers.

/// Name of each number, "" for unknown ones.
///
/// 1 to 77 have the names that tt-smi 6.8.2 uses in its snapshots (tt-umd 0.9.17, `TelemetryTag`), so that
/// programs which read snapshots find them. 57, 72 and all from 78 on have the names of the firmware
/// (tt-system-firmware, `telemetry.h`), as in `ttwind-info telemetry`.
#[rustfmt::skip]
const NAMES: [&str; 101] = [
    "", "BOARD_ID_HIGH", "BOARD_ID_LOW", "ASIC_ID", "HARVESTING_STATE", "UPDATE_TELEM_SPEED", "VCORE", "TDP", "TDC",
    "VDD_LIMITS", "THM_LIMIT_SHUTDOWN", "ASIC_TEMPERATURE", "VREG_TEMPERATURE", "BOARD_TEMPERATURE", "AICLK", "AXICLK",
    "ARCCLK", "L2CPUCLK0", "L2CPUCLK1", "L2CPUCLK2", "L2CPUCLK3", "ETH_LIVE_STATUS", "DDR_STATUS", "DDR_SPEED",
    "ETH_FW_VERSION", "GDDR_FW_VERSION", "DM_APP_FW_VERSION", "DM_BL_FW_VERSION", "FLASH_BUNDLE_VERSION",
    "CM_FW_VERSION", "L2CPU_FW_VERSION", "FAN_SPEED", "TIMER_HEARTBEAT", "TELEMETRY_ENUM_COUNT", "ENABLED_TENSIX_COL",
    "ENABLED_ETH", "ENABLED_GDDR", "ENABLED_L2CPU", "PCIE_USAGE", "INPUT_CURRENT", "NOC_TRANSLATION", "FAN_RPM",
    "GDDR_0_1_TEMP", "GDDR_2_3_TEMP", "GDDR_4_5_TEMP", "GDDR_6_7_TEMP", "GDDR_0_1_CORR_ERRS", "GDDR_2_3_CORR_ERRS",
    "GDDR_4_5_CORR_ERRS", "GDDR_6_7_CORR_ERRS", "GDDR_UNCORR_ERRS", "MAX_GDDR_TEMP", "ASIC_LOCATION",
    "BOARD_POWER_LIMIT", "INPUT_POWER", "TDC_LIMIT_MAX", "THM_LIMIT_THROTTLE", "FW_BUILD_DATE", "TT_FLASH_VERSION",
    "ENABLED_TENSIX_ROW", "THERM_TRIP_COUNT", "ASIC_ID_HIGH", "ASIC_ID_LOW", "AICLK_LIMIT_MAX", "TDP_LIMIT_MAX",
    "AICLK_ARB_MIN", "AICLK_ARB_MAX", "ENABLED_MIN_ARB", "ENABLED_MAX_ARB", "AICLK_PPM_INFO", "HOST_AICLK_LIMIT",
    "SMBUS_ERRORS", "GDDR_MRISC_NOC2AXI_PORT", "GDDR_WEST_IO_POWER", "GDDR_EAST_IO_POWER", "KERNEL_THROTTLER",
    "NOP_START_COUNT", "NOP_ON_DURATION", "FW_CAPABILITIES_0", "FW_ACTIVE_CONFIG_0", "FLASH_JEDEC_ID", "CCFGOVR_STATE",
    "CCFGOVR_SEQ", "BOARD_ID_EXT_HIGH", "BOARD_ID_EXT_MIDDLE", "BOARD_ID_EXT_LOW", "EVENT_RING_ADDR",
    "GDDR_MRISC_TRANSLATED_ROW", "VCOREM_POWER", "SERDES_VDDL_POWER", "SERDES_VDD_POWER", "SERDES_VDDH_POWER",
    "GDDR_VDDR_POWER", "GDDR_VDDA_EAST_POWER", "GDDR_VDDA_WEST_POWER", "EFUSE_HARVESTED_TENSIX_COL",
    "EFUSE_HARVESTED_GDDR", "EFUSE_HARVESTED_ETH", "EFUSE_HARVESTED_L2CPU", "GDDR_MRISC_UNRESPONSIVE",
    "SUBSTRATE_VERSION",
];

pub fn name(tag: u32) -> String {
    match NAMES.get(tag as usize) {
        Some(name) if !name.is_empty() => name.to_string(),
        _ => format!("TAG_{tag}"),
    }
}

pub const BOARD_ID_HIGH: u32 = 1;
pub const BOARD_ID_LOW: u32 = 2;
pub const VCORE: u32 = 6;
pub const TDP: u32 = 7;
pub const TDC: u32 = 8;
pub const VDD_LIMITS: u32 = 9;
pub const THM_LIMIT_SHUTDOWN: u32 = 10;
pub const ASIC_TEMPERATURE: u32 = 11;
pub const AICLK: u32 = 14;
pub const DDR_STATUS: u32 = 22;
pub const DDR_SPEED: u32 = 23;
pub const ETH_FW_VERSION: u32 = 24;
pub const GDDR_FW_VERSION: u32 = 25;
pub const DM_APP_FW_VERSION: u32 = 26;
pub const DM_BL_FW_VERSION: u32 = 27;
pub const FLASH_BUNDLE_VERSION: u32 = 28;
pub const CM_FW_VERSION: u32 = 29;
pub const TIMER_HEARTBEAT: u32 = 32;
pub const ENABLED_TENSIX_COL: u32 = 34;
pub const ENABLED_GDDR: u32 = 36;
pub const FAN_RPM: u32 = 41;
/// The first of four, for two channels each.
pub const GDDR_0_1_TEMP: u32 = 42;
/// The first of four, for two channels each.
pub const GDDR_0_1_CORR_ERRS: u32 = 46;
pub const GDDR_UNCORR_ERRS: u32 = 50;
pub const MAX_GDDR_TEMP: u32 = 51;
pub const BOARD_POWER_LIMIT: u32 = 53;
pub const INPUT_POWER: u32 = 54;
pub const TDC_LIMIT_MAX: u32 = 55;
pub const THM_LIMIT_THROTTLE: u32 = 56;
pub const FW_BUILD_DATE: u32 = 57;
pub const TT_FLASH_VERSION: u32 = 58;
pub const ENABLED_TENSIX_ROW: u32 = 59;
pub const THERM_TRIP_COUNT: u32 = 60;
pub const AICLK_LIMIT_MAX: u32 = 63;
pub const TDP_LIMIT_MAX: u32 = 64;
pub const GDDR_MRISC_UNRESPONSIVE: u32 = 99;

/// The tags that a snapshot always names, with null for those that the firmware does not report.
pub const ALWAYS_NAMED: std::ops::RangeInclusive<u32> = 1..=68;
