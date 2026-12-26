// SPDX-License-Identifier: Apache-2.0
//
// What ttwindtm.sys and its helper have to agree on. Include after
// initguid.h and a header that has DEVPROPKEY.
#pragma once

// The helper makes one device with this hardware ID for every card.
// In front of it goes one with the board, "TTWindTaskManager&DEV_B140&SUBSYS_00401E52", for the name.
#define TTWINDTM_HARDWARE_ID L"TTWindTaskManager"

// On that device: which card it shows, as the device interface path that
// Windows gives to programs (a string).
// {7C1D8E0B-52B4-4E0E-9C3B-6B1D0B0E7A55}, 2
DEFINE_DEVPROPKEY(DEVPKEY_TTWindTM_Card, 0x7c1d8e0b, 0x52b4, 0x4e0e, 0x9c, 0x3b, 0x6b, 0x1d, 0x0b, 0x0e, 0x7a, 0x55, 2);

#define TTWINDTM_LINK_CHARS 300

// What the driver tells the helper (KMTQAITYPE_UMDRIVERPRIVATE).
typedef struct {
    unsigned __int64 MemoryUsed;    // of the card, in bytes
} TTWINDTM_STATE;

// Private data of an allocation: all of them stand for memory of the card.
typedef struct {
    unsigned __int64 Size;
} TTWINDTM_ALLOCATION;

// The helper submits one packet this often.
#define TTWINDTM_PERIOD_MS 100
// The engines of the adapter: NODES in ttwindtm.c. Each gets its own submissions.
#define TTWINDTM_ENGINES 5
