// SPDX-License-Identifier: Apache-2.0
//! What Windows knows: this PC, the time, and the programs behind process numbers.

use std::mem::{size_of, zeroed};
use std::ptr::{null, null_mut};

use windows_sys::Wdk::System::SystemServices::RtlGetVersion;
use windows_sys::Wdk::System::Threading::{NtQueryInformationProcess, ProcessCommandLineInformation};
use windows_sys::Win32::Foundation::{CloseHandle, HANDLE, UNICODE_STRING};
use windows_sys::Win32::Security::{GetTokenInformation, LookupAccountSidW, TOKEN_QUERY, TOKEN_USER, TokenUser};
use windows_sys::Win32::System::SystemInformation::*;
use windows_sys::Win32::System::Threading::{
    OpenProcess, OpenProcessToken, PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION, QueryFullProcessImageNameW,
};

pub struct Host {
    pub windows: String,
    pub release: &'static str,
    pub name: String,
    pub memory: String,
}

pub fn host() -> Host {
    // SAFETY: both structures are plain numbers and know their own size.
    let (version, memory) = unsafe {
        let mut version: OSVERSIONINFOW = zeroed();
        version.dwOSVersionInfoSize = size_of::<OSVERSIONINFOW>() as u32;
        RtlGetVersion(&mut version);
        let mut memory: MEMORYSTATUSEX = zeroed();
        memory.dwLength = size_of::<MEMORYSTATUSEX>() as u32;
        GlobalMemoryStatusEx(&mut memory);
        (version, memory)
    };
    // Windows 11 still calls itself 10.0; its builds begin with 22000
    let release = if version.dwBuildNumber >= 22000 { "11" } else { "10" };
    let (major, minor, build) = (version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber);
    Host {
        windows: format!("Windows {release} ({major}.{minor}.{build})"),
        release,
        name: std::env::var("COMPUTERNAME").unwrap_or_default(),
        memory: format!("{:.2} GB", memory.ullTotalPhys as f64 / (1u64 << 30) as f64),
    }
}

/// Local time: year, month, day, hour, minute, second, millisecond.
pub fn now() -> [u16; 7] {
    // SAFETY: the structure is plain numbers.
    let t = unsafe {
        let mut time = zeroed();
        GetLocalTime(&mut time);
        time
    };
    [t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds]
}

#[derive(Clone, Debug, PartialEq)]
pub struct Process {
    pub id: u32,
    pub user: String,
    pub command: String,
}

struct Closing(HANDLE);

impl Drop for Closing {
    fn drop(&mut self) {
        // SAFETY: the handle is open and nobody uses it afterwards.
        unsafe { CloseHandle(self.0) };
    }
}

/// "N/A" for what Windows does not tell this user, such as the programs of another one.
pub fn process(id: u32) -> Process {
    // SAFETY: no pointers.
    let handle = unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, id) };
    let unknown = || "N/A".to_string();
    if handle.is_null() {
        return Process { id, user: unknown(), command: unknown() };
    }
    let process = Closing(handle);
    Process {
        id,
        user: user(&process).unwrap_or_else(unknown),
        command: command_line(&process).or_else(|| image(&process)).unwrap_or_else(unknown),
    }
}

fn command_line(process: &Closing) -> Option<String> {
    let mut buffer = vec![0u64; 8192]; // 64 KiB: the longest command line and its header. u64 for the alignment
    let size = (buffer.len() * 8) as u32;
    let mut returned = 0;
    // SAFETY: Windows writes at most `size` bytes: a UNICODE_STRING that points to the text behind it in the buffer.
    unsafe {
        let answer = buffer.as_mut_ptr().cast();
        if NtQueryInformationProcess(process.0, ProcessCommandLineInformation, answer, size, &mut returned) < 0 {
            return None;
        }
        let text = &*buffer.as_ptr().cast::<UNICODE_STRING>();
        if text.Buffer.is_null() || text.Length == 0 {
            return None;
        }
        Some(String::from_utf16_lossy(std::slice::from_raw_parts(text.Buffer, text.Length as usize / 2)))
    }
}

fn image(process: &Closing) -> Option<String> {
    let mut path = vec![0u16; 1024];
    let mut length = path.len() as u32;
    // SAFETY: `length` is the size of the buffer.
    let found = unsafe { QueryFullProcessImageNameW(process.0, PROCESS_NAME_WIN32, path.as_mut_ptr(), &mut length) };
    (found != 0).then(|| String::from_utf16_lossy(&path[..length as usize]))
}

fn user(process: &Closing) -> Option<String> {
    let mut buffer = [0u64; 32]; // a TOKEN_USER with the longest SID has 84 bytes. u64 for the alignment
    let mut name = [0u16; 257];
    let mut domain = [0u16; 257];
    let (mut name_length, mut domain_length) = (name.len() as u32, domain.len() as u32);
    // SAFETY: every size is that of the buffer before it, and `buffer` outlives the SID in it.
    unsafe {
        let mut token = null_mut();
        if OpenProcessToken(process.0, TOKEN_QUERY, &mut token) == 0 {
            return None;
        }
        let token = Closing(token);
        let mut returned = 0;
        let size = size_of_val(&buffer) as u32;
        if GetTokenInformation(token.0, TokenUser, buffer.as_mut_ptr().cast(), size, &mut returned) == 0 {
            return None;
        }
        let sid = (*buffer.as_ptr().cast::<TOKEN_USER>()).User.Sid;
        let mut kind = 0;
        let (name, domain) = (name.as_mut_ptr(), domain.as_mut_ptr());
        if LookupAccountSidW(null(), sid, name, &mut name_length, domain, &mut domain_length, &mut kind) == 0 {
            return None;
        }
    }
    Some(String::from_utf16_lossy(&name[..name_length as usize]))
}

#[cfg(test)]
mod tests {
    #[test]
    fn finds_itself() {
        let me = super::process(std::process::id());
        assert_eq!(me.user, std::env::var("USERNAME").unwrap());
        assert!(me.command.contains("tt_smi"), "{}", me.command);
        assert_eq!(super::process(3).command, "N/A"); // process numbers are multiples of 4
    }
}
