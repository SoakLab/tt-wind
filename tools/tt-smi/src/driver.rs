// SPDX-License-Identifier: Apache-2.0
//! Talks to the tt-wind driver. Structures and codes are those of `driver/ttwind_ioctl.h`.
//!
//! The only file besides `host.rs` with unsafe code.

use std::io;
use std::mem::{size_of, zeroed};
use std::ptr::{null, null_mut};

use windows_sys::Win32::Devices::DeviceAndDriverInstallation::*;
use windows_sys::Win32::Devices::Properties::{DEVPKEY_Device_DriverVersion, DEVPKEY_Device_InstanceId};
use windows_sys::Win32::Foundation::{
    CloseHandle, DEVPROPKEY, ERROR_DEVICE_HARDWARE_ERROR, ERROR_DEVICE_REINITIALIZATION_NEEDED, ERROR_INVALID_PARAMETER,
    ERROR_NOT_READY, ERROR_NOT_SUPPORTED, GENERIC_READ, GENERIC_WRITE, HANDLE, INVALID_HANDLE_VALUE,
};
use windows_sys::Win32::Storage::FileSystem::{CreateFileW, FILE_SHARE_READ, FILE_SHARE_WRITE, OPEN_EXISTING};
use windows_sys::Win32::System::IO::DeviceIoControl;
use windows_sys::core::GUID;

/// GUID_DEVINTERFACE_TTWIND, and GUID_DEVINTERFACE_TTWIND_WORMHOLE since driver 100.4.11.0
const INTERFACES: [(Chip, GUID); 2] = [
    (Chip::Blackhole, GUID::from_u128(0x1f26945f_8d80_4dbe_b4af_7c60eb3c630f)),
    (Chip::Wormhole, GUID::from_u128(0x2467a0f6_bf42_4601_8fbe_8f91adf7c5fc)),
];

/// Two kinds of chip with different numbers. The driver has only telemetry and resets for Wormhole.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord)]
pub enum Chip {
    #[default]
    Blackhole,
    Wormhole,
}

/// CTL_CODE(TTWIND_DEVICE_TYPE, function, METHOD_BUFFERED, FILE_ANY_ACCESS)
const fn code(function: u32) -> u32 {
    0x8D80 << 16 | function << 2
}
const GET_DEVICE_INFO: u32 = code(0x800);
const RESET_DEVICE: u32 = code(0x808);
const POST_RESET: u32 = code(0x80A);
const LINK_STATUS: u32 = code(0x80E);
const TELEMETRY: u32 = code(0x810);
const GET_USE: u32 = code(0x812);
const TELEMETRY_LIST: u32 = code(0x813);
const TRAFFIC: u32 = code(0x814);

/// TTWIND_RESET_BY_OTHERS and TTWIND_POST_RESET_CANCEL
const BY_OTHERS: u32 = 1;
const CANCEL: u32 = 1;

/// What the driver answers with: plain numbers, for which every bit pattern is valid.
trait Answer {}

#[repr(C)]
struct DeviceInfo {
    ids: [u16; 4], // vendor, device, subsystem vendor, subsystem
    bus: u8,
    device: u8,
    function: u8,
    reserved0: u8,
    domain: u16,
    reserved1: u16,
    bar_count: u32,
    reserved2: u32,
    bars: [[u64; 2]; 6],
}

#[repr(C)]
struct LinkStatus {
    device_capabilities: u32,
    link_capabilities: u32,
    device_control: u16,
    link_status: u16,
    command: u16,
    capability_offset: u16,
}

#[repr(C)]
struct Telemetry {
    valid: u64,
    flags: u32,
    process_count: u32,
    process_ids: [u32; 16],
    values: [u32; 64],
}

#[repr(C)]
struct TelemetryList {
    count: u32,
    flags: u32,
    entries: [[u32; 2]; 256], // tag, value
}

const AT_REST: u32 = 1;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Use {
    pub memory_used: u64,
    pub busy_per_mille: u32,
    reserved: u32,
}

/// Counted in words of 64 bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Traffic {
    pub to_card: u64,
    pub from_card: u64,
    pub from_memory: u64,
    pub to_memory: u64,
}
pub const TRAFFIC_WORD_BYTES: u64 = 64;

impl Answer for DeviceInfo {}
impl Answer for LinkStatus {}
impl Answer for Telemetry {}
impl Answer for TelemetryList {}
impl Answer for Use {}
impl Answer for Traffic {}

// the same checks as at the end of ttwind_ioctl.h
const _: () = {
    assert!(size_of::<DeviceInfo>() == 120);
    assert!(size_of::<LinkStatus>() == 16);
    assert!(size_of::<Telemetry>() == 336);
    assert!(size_of::<TelemetryList>() == 2056);
    assert!(size_of::<Use>() == 16);
    assert!(size_of::<Traffic>() == 32);
};

/// The slot: PCIe generation and number of lanes, now and at best.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Link {
    pub speed: u32,
    pub width: u32,
    pub max_speed: u32,
    pub max_width: u32,
}

/// Everything the driver knows about a card at one moment.
#[derive(Clone, Debug, Default)]
pub struct Reading {
    pub chip: Chip,
    pub bus_id: String,
    pub link: Link,
    /// The firmware's telemetry table: tag, value.
    pub telemetry: Vec<(u32, u32)>,
    pub at_rest: bool,
    /// The programs that have the card open, without those that only watch.
    pub processes: Vec<u32>,
    /// This and the traffic are not known of a Wormhole card.
    pub usage: Option<Use>,
    pub traffic: Option<Traffic>,
}

/// What Windows knows of a card, which it also says of one that does not answer.
#[derive(Clone, Debug, PartialEq)]
pub struct Place {
    pub bus_id: String,
    /// The PCI bus alone.
    pub bus: u8,
    /// The board's part number.
    pub board: u16,
}

/// A card that Windows lists, answering or not.
#[derive(Clone, Debug, PartialEq)]
pub struct Card {
    pub chip: Chip,
    path: Vec<u16>, // ends with 0
}

/// The cards in the order in which tt-umd and tt-metal number them on Windows:
/// sorted by path without regard to case (`sorted_interface_paths` in tt-kmd-lib).
/// They know no Wormhole cards there, so those come last.
pub fn cards() -> io::Result<Vec<Card>> {
    let mut all = Vec::new();
    for (chip, interface) in INTERFACES {
        all.append(&mut cards_with(chip, &interface)?);
    }
    Ok(all)
}

fn cards_with(chip: Chip, interface: &GUID) -> io::Result<Vec<Card>> {
    loop {
        let mut size = 0;
        // SAFETY: the pointers are valid for the calls, and `size` is the length of `list`.
        let (result, list) = unsafe {
            let result = CM_Get_Device_Interface_List_SizeW(&mut size, interface, null(), CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
            if result != CR_SUCCESS {
                return Err(io::Error::other(format!("Windows cannot list the cards (CONFIGRET {result})")));
            }
            let mut list = vec![0u16; size as usize];
            let present = CM_GET_DEVICE_INTERFACE_LIST_PRESENT;
            (CM_Get_Device_Interface_ListW(interface, null(), list.as_mut_ptr(), size, present), list)
        };
        match result {
            CR_SUCCESS => {
                let paths = list.split(|c| *c == 0).filter(|path| !path.is_empty());
                let mut cards: Vec<Card> = paths.map(|path| Card { chip, path: [path, &[0]].concat() }).collect();
                cards.sort_by_key(Card::name);
                return Ok(cards);
            }
            CR_BUFFER_SMALL => continue, // another card has arrived in between
            _ => return Err(io::Error::other(format!("Windows cannot list the cards (CONFIGRET {result})"))),
        }
    }
}

impl Card {
    #[cfg(test)]
    pub fn made_up(chip: Chip) -> Card {
        Card { chip, path: vec![0] }
    }

    /// Stays the same while the card is in its slot.
    pub fn name(&self) -> String {
        String::from_utf16_lossy(&self.path[..self.path.len() - 1]).to_lowercase()
    }

    pub fn driver_version(&self) -> Option<String> {
        let instance = property(|kind, buffer, size| {
            // SAFETY: `property` passes a buffer of `size` bytes, and the path ends with 0.
            unsafe { CM_Get_Device_Interface_PropertyW(self.path.as_ptr(), &DEVPKEY_Device_InstanceId, kind, buffer, size, 0) }
        })?;
        let mut node = 0;
        // SAFETY: the instance ends with 0.
        if unsafe { CM_Locate_DevNodeW(&mut node, instance.as_ptr(), CM_LOCATE_DEVNODE_NORMAL) } != CR_SUCCESS {
            return None;
        }
        const VERSION: DEVPROPKEY = DEVPKEY_Device_DriverVersion;
        // SAFETY: as above.
        let version = property(|kind, buffer, size| unsafe { CM_Get_DevNode_PropertyW(node, &VERSION, kind, buffer, size, 0) })?;
        Some(String::from_utf16_lossy(&version).trim_end_matches('\0').to_string())
    }

    /// Opens the card only to watch: a card at rest stays at rest.
    pub fn watch(&self) -> io::Result<Watcher> {
        let monitor = [&self.path[..self.path.len() - 1], &"\\monitor\0".encode_utf16().collect::<Vec<_>>()].concat();
        Handle::open(&monitor).map(|handle| Watcher(handle, self.chip))
    }

    /// Opens the card like a program that uses it, which wakes it.
    pub fn open(&self) -> io::Result<Resetter> {
        Handle::open(&self.path).map(Resetter)
    }
}

/// Asks for a text property; the answer is UTF-16 that ends with 0.
fn property(ask: impl Fn(*mut u32, *mut u8, *mut u32) -> CONFIGRET) -> Option<Vec<u16>> {
    let mut buffer = [0u16; 512];
    let (mut kind, mut size) = (0, 1022); // the last character stays 0
    let result = ask(&mut kind, buffer.as_mut_ptr().cast(), &mut size);
    (result == CR_SUCCESS).then(|| buffer[..size as usize / 2 + 1].to_vec())
}

struct Handle(HANDLE);

// SAFETY: a file handle can be used from any thread.
unsafe impl Send for Handle {}

impl Drop for Handle {
    fn drop(&mut self) {
        // SAFETY: the handle is open and nobody uses it afterwards.
        unsafe { CloseHandle(self.0) };
    }
}

impl Handle {
    fn open(path: &[u16]) -> io::Result<Handle> {
        assert_eq!(path.last(), Some(&0));
        let share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        // SAFETY: the path ends with 0.
        let handle =
            unsafe { CreateFileW(path.as_ptr(), GENERIC_READ | GENERIC_WRITE, share, null(), OPEN_EXISTING, 0, null_mut()) };
        if handle == INVALID_HANDLE_VALUE { Err(io::Error::last_os_error()) } else { Ok(Handle(handle)) }
    }

    fn ask<T: Answer>(&self, code: u32) -> io::Result<T> {
        let size = size_of::<T>() as u32;
        let mut returned = 0;
        // SAFETY: an Answer consists of numbers, so zeros are one, and the driver writes at most `size` bytes into it.
        let (done, answer) = unsafe {
            let mut answer: T = zeroed();
            let done = DeviceIoControl(self.0, code, null(), 0, (&raw mut answer).cast(), size, &mut returned, null_mut());
            (done, answer)
        };
        if done == 0 {
            Err(io::Error::last_os_error())
        } else if returned < size {
            Err(io::Error::other("the driver is older than this program"))
        } else {
            Ok(answer)
        }
    }

    /// Sends one of the two reset requests, whose input is the flags and a 0.
    fn tell(&self, code: u32, flags: u32) -> io::Result<()> {
        let input = [flags, 0];
        let mut returned = 0;
        // SAFETY: the driver reads 8 bytes from `input` and writes nothing.
        let done = unsafe { DeviceIoControl(self.0, code, input.as_ptr().cast(), 8, null_mut(), 0, &mut returned, null_mut()) };
        if done == 0 { Err(io::Error::last_os_error()) } else { Ok(()) }
    }
}

pub struct Watcher(Handle, Chip);

impl Watcher {
    pub fn read(&self) -> io::Result<Reading> {
        let info: DeviceInfo = self.0.ask(GET_DEVICE_INFO)?;
        let link: LinkStatus = self.0.ask(LINK_STATUS)?;
        let list: TelemetryList = self.0.ask(TELEMETRY_LIST)?;
        let table: Telemetry = self.0.ask(TELEMETRY)?;
        let speed_and_width = |register: u32| (register & 0xF, register >> 4 & 0x3F);
        let (speed, width) = speed_and_width(link.link_status.into());
        let (max_speed, max_width) = speed_and_width(link.link_capabilities);
        let programs_tell = self.1 == Chip::Blackhole;
        Ok(Reading {
            chip: self.1,
            bus_id: info.bus_id(),
            link: Link { speed, width, max_speed, max_width },
            telemetry: list.entries.iter().take(list.count as usize).map(|e| (e[0], e[1])).collect(),
            at_rest: list.flags & AT_REST != 0,
            processes: table.process_ids.iter().take(table.process_count as usize).copied().collect(),
            usage: programs_tell.then(|| self.0.ask(GET_USE)).transpose()?,
            traffic: programs_tell.then(|| self.0.ask(TRAFFIC)).transpose()?,
        })
    }

    /// Works also while the card does not answer.
    pub fn place(&self) -> io::Result<Place> {
        let info: DeviceInfo = self.0.ask(GET_DEVICE_INFO)?;
        Ok(Place { bus_id: info.bus_id(), bus: info.bus, board: info.ids[3] })
    }
}

impl DeviceInfo {
    fn bus_id(&self) -> String {
        format!("{:04x}:{:02x}:{:02x}.{:x}", self.domain, self.bus, self.device, self.function)
    }
}

pub struct Resetter(Handle);

impl Resetter {
    /// Asks for the reset and returns at once. `finish` has to follow.
    pub fn start(&self) -> io::Result<()> {
        self.0.tell(RESET_DEVICE, 0)
    }

    /// Prepares the card for a reset that somebody else triggers. `finish` or `cancel` has to follow.
    pub fn make_ready(&self) -> io::Result<()> {
        self.0.tell(RESET_DEVICE, BY_OTHERS)
    }

    /// Takes `make_ready` back. Only when that reset certainly does not come: a card that is touched while it goes away
    /// can stop the PC.
    pub fn cancel(&self) -> io::Result<()> {
        self.0.tell(POST_RESET, CANCEL)
    }

    /// Brings the card back. Fails while the card is not there yet, and can wait a minute for its firmware.
    pub fn finish(&self) -> io::Result<()> {
        self.0.tell(POST_RESET, 0)
    }
}

/// The error in words, and what to do about it, as `ttwind-info` says it.
/// ERROR_NOT_SUPPORTED comes only from a Wormhole card here; `reset::why` knows about a p300.
pub fn explain(error: &io::Error) -> String {
    let advice = match error.raw_os_error().unwrap_or(0) as u32 {
        ERROR_NOT_READY => " The card's firmware is still starting. After power-on this can take a minute.",
        ERROR_DEVICE_REINITIALIZATION_NEEDED => {
            " The driver keeps away from the card: it has stopped answering, or a reset is not finished. \
             If this stays, shut the PC down and switch its power off and on."
        }
        ERROR_DEVICE_HARDWARE_ERROR => {
            " The card's firmware does not answer, so it cannot reset the card. Nothing was changed. \
             Shut the PC down and switch its power off and on."
        }
        ERROR_NOT_SUPPORTED => " The firmware of a Wormhole card has to be 18.4 or newer.",
        ERROR_INVALID_PARAMETER => " The driver is older than this program.",
        _ => "",
    };
    format!("{error}{advice}")
}
