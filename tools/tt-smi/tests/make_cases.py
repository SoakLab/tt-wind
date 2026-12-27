# SPDX-License-Identifier: Apache-2.0
"""Writes cases.json: made-up telemetry and what Tenstorrent's tt-smi 6.8.2 makes of it.

    python make_cases.py > cases.json

Needs tt-smi 6.8.2, for example from its folder with a virtual environment. Does not touch a card.
"""
import json
import pathlib
import sys
import types


class Missing(types.ModuleType):
    """tt-smi loads Linux modules that this part of it does not use."""

    def __getattr__(self, name):
        if name.startswith("__"):
            raise AttributeError(name)
        return type(name, (), {})


for name in ("pwd", "fcntl", "pyluwen"):
    sys.modules.setdefault(name, Missing(name))

import tt_umd
from tt_smi import constants
from tt_smi.backend import TTSMIBackend

names = {tag.value: tag.name for tag in tt_umd.TelemetryTag}
names[constants.TAG_INPUT_POWER] = "INPUT_POWER"
del names[80]  # NUMBER_OF_TAGS is the end of the list, not a tag


class Backend(TTSMIBackend):
    is_blackhole = lambda self, card: True
    is_wormhole = lambda self, card: False
    get_pci_bdf = lambda self, card: "0000:00:00.0"


def tt_smi(telemetry):
    b = Backend.__new__(Backend)
    b.use_umd, b.devices = True, {0: None}
    b.smbus_telem_info = [{name: hex(telemetry[tag]) if tag in telemetry else None for tag, name in names.items()}]
    b.pci_properties = [dict.fromkeys(constants.PCI_PROPERTIES)]
    parts = {
        "smbus_telem": b.smbus_telem_info[0], "board_info": b.get_device_info(0), "telemetry": b.get_chip_telemetry(0),
        "gddr_telemetry": b.get_gddr_telemetry(0), "firmwares": b.get_firmware_versions(0), "limits": b.get_chip_limits(0),
    }
    for name in ("bus_id", "pcie_speed", "pcie_width"):  # not from the telemetry
        del parts["board_info"][name]
    del parts["firmwares"]["cm_fw_date"]  # made from another number by mistake: "2020-00-40"
    return parts


# p150a with firmware 19.18; the numbers that identify the card are made up
p150a = {
    1: 0x403, 2: 0x31000001, 4: 0, 5: 100, 6: 725, 7: 23, 8: 32, 9: 0x38402BC, 10: 110, 11: 0x367172, 12: 0, 13: 0, 14: 800,
    15: 960, 16: 800, 21: 0, 22: 0x55555555, 23: 16000, 24: 0x10D01, 25: 0x20012, 26: 0x220000, 27: 0, 28: 0x13120000,
    29: 0x280000, 30: 0, 31: 28, 32: 26265, 33: 101, 34: 0xFFF, 35: 0x3EDF, 36: 0xFF, 37: 15, 38: 1, 40: 1, 41: 1600,
    42: 0x30313233, 43: 0x2E2F3034, 44: 0x32303236, 45: 0x2E323037, 46: 0, 47: 0, 48: 0, 49: 0, 50: 0, 51: 50, 52: 0, 53: 300,
    54: 94, 55: 200, 56: 90, 60: 0, 61: 0, 62: 1, 63: 1350, 64: 150, 65: 0x10320, 66: 0x80546, 67: 3, 68: 0x1D1,
}
cases = {
    "p150a": p150a,
    "p100a, one memory channel left out": p150a | {1: 0x433, 22: 0x5545_5545, 36: 0xFB},
    "p300a, a channel that never started": p150a | {1: 0x453, 22: 0x1555_1555},
    "firmware before 19.7": p150a | {28: 0x120A0000, 22: 0x5555},
    "firmware before 19.7, a channel failed": p150a | {28: 0x120A0000, 22: 0x5595},
    "memory errors": p150a | {46: 0x04030201, 49: 0xFF000010, 50: 0b1000_0000_0000_0110, 22: 0x55595555},
    "a self-test failed": p150a | {22: 0x5555_5555 ^ 0x000C_0000},
    "below zero, odd memory speed, other versions": p150a | {11: 0xFFF6_8000, 23: 12500, 25: 0, 58: 0x03050100, 28: 0x13070003},
}
out = [{"name": name, "telemetry": sorted(map(list, t.items())), "tt_smi": tt_smi(t)} for name, t in cases.items()]
json.dump(out, sys.stdout, indent=1)
