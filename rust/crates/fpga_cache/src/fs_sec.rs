//! Private filesystem primitives, full ancestor symlink guards, FD-anchored POSIX operations
//! (openat/mkdirat/renameat/unlinkat/fchmod), born-0700/born-0600 creation,
//! and bounded cross-process per-key & namespace-budget locking.

#[cfg(unix)]
use std::ffi::CString;
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{Duration, Instant};

#[cfg(unix)]
use std::os::unix::ffi::OsStrExt;
#[cfg(unix)]
use std::os::unix::fs::MetadataExt;
#[cfg(unix)]
use std::os::unix::io::{AsRawFd, FromRawFd, RawFd};

#[cfg(windows)]
use std::os::windows::ffi::OsStrExt;
#[cfg(windows)]
use std::os::windows::io::{AsRawHandle, FromRawHandle, RawHandle};
#[cfg(windows)]
use std::path::Prefix;

static TEMP_NONCE: AtomicU64 = AtomicU64::new(1);

pub const NAMESPACE_DIR_NAME: &str = "fpga_analyzer_yosys_l2_v3";
pub const NAMESPACE_MARKER_NAME: &str = ".fpga_analyzer_l2_namespace";
pub const BUDGET_LOCK_NAME: &str = "_budget.lock";

#[cfg(unix)]
mod unix_sys {
    pub const LOCK_EX: i32 = 2;
    pub const LOCK_NB: i32 = 4;
    pub const LOCK_UN: i32 = 8;

    #[cfg(target_os = "macos")]
    pub const O_RDONLY: i32 = 0x0;
    #[cfg(target_os = "macos")]
    pub const O_WRONLY: i32 = 0x1;
    #[cfg(target_os = "macos")]
    pub const O_RDWR: i32 = 0x2;
    #[cfg(target_os = "macos")]
    pub const O_CREAT: i32 = 0x200;
    #[cfg(target_os = "macos")]
    pub const O_EXCL: i32 = 0x800;
    #[cfg(target_os = "macos")]
    pub const O_NOFOLLOW: i32 = 0x100;
    #[cfg(target_os = "macos")]
    pub const O_DIRECTORY: i32 = 0x100000;
    #[cfg(target_os = "macos")]
    pub const O_CLOEXEC: i32 = 0x1000000;
    #[cfg(target_os = "macos")]
    pub const ELOOP: i32 = 62;
    #[cfg(target_os = "macos")]
    pub const ENOENT: i32 = 2;
    #[cfg(target_os = "macos")]
    pub const EEXIST: i32 = 17;
    #[cfg(target_os = "macos")]
    pub const ENOTDIR: i32 = 20;
    #[cfg(target_os = "macos")]
    pub const EAGAIN: i32 = 35;
    #[cfg(target_os = "macos")]
    pub const ESRCH: i32 = 3;

    #[cfg(target_os = "linux")]
    pub const O_RDONLY: i32 = 0x0;
    #[cfg(target_os = "linux")]
    pub const O_WRONLY: i32 = 0x1;
    #[cfg(target_os = "linux")]
    pub const O_RDWR: i32 = 0x2;
    #[cfg(target_os = "linux")]
    pub const O_CREAT: i32 = 0x40;
    #[cfg(target_os = "linux")]
    pub const O_EXCL: i32 = 0x80;
    #[cfg(target_os = "linux")]
    pub const O_NOFOLLOW: i32 = 0x20000;
    #[cfg(target_os = "linux")]
    pub const O_DIRECTORY: i32 = 0x10000;
    #[cfg(target_os = "linux")]
    pub const O_CLOEXEC: i32 = 0x80000;
    #[cfg(target_os = "linux")]
    pub const ELOOP: i32 = 40;
    #[cfg(target_os = "linux")]
    pub const ENOENT: i32 = 2;
    #[cfg(target_os = "linux")]
    pub const EEXIST: i32 = 17;
    #[cfg(target_os = "linux")]
    pub const ENOTDIR: i32 = 20;
    #[cfg(target_os = "linux")]
    pub const EAGAIN: i32 = 11;
    #[cfg(target_os = "linux")]
    pub const ESRCH: i32 = 3;

    #[cfg(target_os = "macos")]
    pub type ModeT = u16;
    #[cfg(not(target_os = "macos"))]
    pub type ModeT = u32;

    extern "C" {
        pub fn geteuid() -> u32;
        pub fn flock(fd: i32, operation: i32) -> i32;
        pub fn open(pathname: *const u8, flags: i32, ...) -> i32;
        pub fn openat(dirfd: i32, pathname: *const u8, flags: i32, ...) -> i32;
        pub fn mkdirat(dirfd: i32, pathname: *const u8, mode: ModeT) -> i32;
        pub fn fchmod(fd: i32, mode: ModeT) -> i32;
        pub fn renameat(olddirfd: i32, oldpath: *const u8, newdirfd: i32, newpath: *const u8) -> i32;
        pub fn unlinkat(dirfd: i32, pathname: *const u8, flags: i32) -> i32;
        pub fn readlinkat(dirfd: i32, pathname: *const u8, buf: *mut u8, bufsiz: usize) -> isize;
        pub fn kill(pid: i32, sig: i32) -> i32;
    }
}

#[cfg(windows)]
mod win_sys {
    use core::ffi::c_void;

    pub type HANDLE = *mut c_void;
    pub type BOOL = i32;
    pub type DWORD = u32;

    pub const INVALID_HANDLE_VALUE: HANDLE = (-1isize) as HANDLE;
    pub const INVALID_FILE_ATTRIBUTES: DWORD = 0xFFFF_FFFF;

    pub const GENERIC_ALL: DWORD = 0x1000_0000;
    pub const GENERIC_READ: DWORD = 0x8000_0000;
    pub const GENERIC_WRITE: DWORD = 0x4000_0000;

    pub const DELETE: DWORD = 0x0001_0000;
    pub const READ_CONTROL: DWORD = 0x0002_0000;
    pub const WRITE_DAC: DWORD = 0x0004_0000;
    pub const WRITE_OWNER: DWORD = 0x0008_0000;

    pub const FILE_WRITE_DATA: DWORD = 0x0000_0002;
    pub const FILE_APPEND_DATA: DWORD = 0x0000_0004;
    pub const FILE_WRITE_EA: DWORD = 0x0000_0010;
    pub const FILE_DELETE_CHILD: DWORD = 0x0000_0040;
    pub const FILE_WRITE_ATTRIBUTES: DWORD = 0x0000_0100;

    /// Any access bit that allows modifying, appending, deleting, or altering security on a cache object.
    pub const UNTRUSTED_MODIFY_MASK: DWORD = FILE_WRITE_DATA
        | FILE_APPEND_DATA
        | FILE_WRITE_EA
        | FILE_DELETE_CHILD
        | FILE_WRITE_ATTRIBUTES
        | DELETE
        | WRITE_DAC
        | WRITE_OWNER
        | GENERIC_WRITE
        | GENERIC_ALL;

    pub const FILE_SHARE_READ: DWORD = 0x0000_0001;
    pub const FILE_SHARE_WRITE: DWORD = 0x0000_0002;
    pub const FILE_SHARE_DELETE: DWORD = 0x0000_0004;
    pub const FILE_SHARE_ALL: DWORD = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

    pub const CREATE_NEW: DWORD = 1;
    pub const OPEN_EXISTING: DWORD = 3;
    pub const OPEN_ALWAYS: DWORD = 4;

    pub const FILE_ATTRIBUTE_READONLY: DWORD = 0x0000_0001;
    pub const FILE_ATTRIBUTE_DIRECTORY: DWORD = 0x0000_0010;
    pub const FILE_ATTRIBUTE_NORMAL: DWORD = 0x0000_0080;
    pub const FILE_ATTRIBUTE_REPARSE_POINT: DWORD = 0x0000_0400;

    pub const FILE_FLAG_OPEN_REPARSE_POINT: DWORD = 0x0020_0000;
    pub const FILE_FLAG_BACKUP_SEMANTICS: DWORD = 0x0200_0000;

    pub const LOCKFILE_FAIL_IMMEDIATELY: DWORD = 0x0000_0001;
    pub const LOCKFILE_EXCLUSIVE_LOCK: DWORD = 0x0000_0002;

    pub const MOVEFILE_REPLACE_EXISTING: DWORD = 0x0000_0001;
    pub const MOVEFILE_WRITE_THROUGH: DWORD = 0x0000_0008;

    pub const PROCESS_QUERY_LIMITED_INFORMATION: DWORD = 0x1000;
    pub const STILL_ACTIVE: DWORD = 259;

    pub const SE_FILE_OBJECT: DWORD = 1;
    pub const OWNER_SECURITY_INFORMATION: DWORD = 0x0000_0001;
    pub const DACL_SECURITY_INFORMATION: DWORD = 0x0000_0004;
    pub const SDDL_REVISION_1: DWORD = 1;

    pub const TOKEN_QUERY: DWORD = 0x0008;
    pub const TOKEN_USER_CLASS: DWORD = 1;
    pub const TOKEN_OWNER_CLASS: DWORD = 4;

    pub const ACL_SIZE_INFORMATION_CLASS: DWORD = 2;
    pub const ACCESS_ALLOWED_ACE_TYPE: u8 = 0;
    pub const ACCESS_ALLOWED_OBJECT_ACE_TYPE: u8 = 5;
    pub const ACCESS_ALLOWED_CALLBACK_ACE_TYPE: u8 = 9;
    pub const ACCESS_ALLOWED_CALLBACK_OBJECT_ACE_TYPE: u8 = 11;
    pub const INHERIT_ONLY_ACE: u8 = 0x08;
    pub const INHERITED_ACE: u8 = 0x10;

    pub const ERROR_SUCCESS: DWORD = 0;
    pub const ERROR_FILE_NOT_FOUND: DWORD = 2;
    pub const ERROR_PATH_NOT_FOUND: DWORD = 3;
    pub const ERROR_ACCESS_DENIED: DWORD = 5;
    pub const ERROR_SHARING_VIOLATION: DWORD = 32;
    pub const ERROR_LOCK_VIOLATION: DWORD = 33;
    pub const ERROR_INVALID_PARAMETER: DWORD = 87;
    pub const ERROR_INSUFFICIENT_BUFFER: DWORD = 122;
    pub const ERROR_ALREADY_EXISTS: DWORD = 183;
    pub const ERROR_IO_PENDING: DWORD = 997;

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct FILETIME {
        pub dw_low_date_time: DWORD,
        pub dw_high_date_time: DWORD,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct BY_HANDLE_FILE_INFORMATION {
        pub dw_file_attributes: DWORD,
        pub ft_creation_time: FILETIME,
        pub ft_last_access_time: FILETIME,
        pub ft_last_write_time: FILETIME,
        pub dw_volume_serial_number: DWORD,
        pub n_file_size_high: DWORD,
        pub n_file_size_low: DWORD,
        pub n_number_of_links: DWORD,
        pub n_file_index_high: DWORD,
        pub n_file_index_low: DWORD,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct OVERLAPPED {
        pub internal: usize,
        pub internal_high: usize,
        pub offset: DWORD,
        pub offset_high: DWORD,
        pub h_event: HANDLE,
    }

    impl Default for OVERLAPPED {
        fn default() -> Self {
            Self {
                internal: 0,
                internal_high: 0,
                offset: 0,
                offset_high: 0,
                h_event: core::ptr::null_mut(),
            }
        }
    }

    #[repr(C)]
    pub struct SECURITY_ATTRIBUTES {
        pub n_length: DWORD,
        pub lp_security_descriptor: *mut c_void,
        pub b_inherit_handle: BOOL,
    }

    #[repr(C)]
    pub struct SID_AND_ATTRIBUTES {
        pub sid: *mut c_void,
        pub attributes: DWORD,
    }

    #[repr(C)]
    pub struct TOKEN_USER {
        pub user: SID_AND_ATTRIBUTES,
    }

    #[repr(C)]
    pub struct TOKEN_OWNER {
        pub owner: *mut c_void,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct ACL_SIZE_INFORMATION {
        pub ace_count: DWORD,
        pub acl_bytes_in_use: DWORD,
        pub acl_bytes_free: DWORD,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct ACE_HEADER {
        pub ace_type: u8,
        pub ace_flags: u8,
        pub ace_size: u16,
    }

    #[repr(C)]
    pub struct ACCESS_ALLOWED_ACE {
        pub header: ACE_HEADER,
        pub mask: DWORD,
        pub sid_start: DWORD,
    }

    #[link(name = "kernel32")]
    extern "system" {
        pub fn CreateFileW(
            lp_file_name: *const u16,
            dw_desired_access: DWORD,
            dw_share_mode: DWORD,
            lp_security_attributes: *mut c_void,
            dw_creation_disposition: DWORD,
            dw_flags_and_attributes: DWORD,
            h_template_file: HANDLE,
        ) -> HANDLE;
        pub fn CreateDirectoryW(
            lp_path_name: *const u16,
            lp_security_attributes: *mut c_void,
        ) -> BOOL;
        pub fn GetFileAttributesW(lp_file_name: *const u16) -> DWORD;
        pub fn GetFileInformationByHandle(
            h_file: HANDLE,
            lp_file_information: *mut BY_HANDLE_FILE_INFORMATION,
        ) -> BOOL;
        pub fn GetDriveTypeW(lp_root_path_name: *const u16) -> DWORD;
        pub fn GetVolumeInformationW(
            lp_root_path_name: *const u16,
            lp_volume_name_buffer: *mut u16,
            n_volume_name_size: DWORD,
            lp_volume_serial_number: *mut DWORD,
            lp_maximum_component_length: *mut DWORD,
            lp_file_system_flags: *mut DWORD,
            lp_file_system_name_buffer: *mut u16,
            n_file_system_name_size: DWORD,
        ) -> BOOL;
        pub fn LockFileEx(
            h_file: HANDLE,
            dw_flags: DWORD,
            dw_reserved: DWORD,
            n_number_of_bytes_to_lock_low: DWORD,
            n_number_of_bytes_to_lock_high: DWORD,
            lp_overlapped: *mut OVERLAPPED,
        ) -> BOOL;
        pub fn UnlockFileEx(
            h_file: HANDLE,
            dw_reserved: DWORD,
            n_number_of_bytes_to_unlock_low: DWORD,
            n_number_of_bytes_to_unlock_high: DWORD,
            lp_overlapped: *mut OVERLAPPED,
        ) -> BOOL;
        pub fn MoveFileExW(
            lp_existing_file_name: *const u16,
            lp_new_file_name: *const u16,
            dw_flags: DWORD,
        ) -> BOOL;
        pub fn DeleteFileW(lp_file_name: *const u16) -> BOOL;
        pub fn CloseHandle(h_object: HANDLE) -> BOOL;
        pub fn GetCurrentProcess() -> HANDLE;
        pub fn OpenProcess(
            dw_desired_access: DWORD,
            b_inherit_handle: BOOL,
            dw_process_id: DWORD,
        ) -> HANDLE;
        pub fn GetExitCodeProcess(h_process: HANDLE, lp_exit_code: *mut DWORD) -> BOOL;
        pub fn LocalFree(h_mem: *mut c_void) -> *mut c_void;
        pub fn GetLastError() -> DWORD;
    }

    #[link(name = "advapi32")]
    extern "system" {
        pub fn OpenProcessToken(
            process_handle: HANDLE,
            desired_access: DWORD,
            token_handle: *mut HANDLE,
        ) -> BOOL;
        pub fn GetTokenInformation(
            token_handle: HANDLE,
            token_information_class: DWORD,
            token_information: *mut c_void,
            token_information_length: DWORD,
            return_length: *mut DWORD,
        ) -> BOOL;
        pub fn GetSecurityInfo(
            handle: HANDLE,
            object_type: DWORD,
            security_info: DWORD,
            ppsid_owner: *mut *mut c_void,
            ppsid_group: *mut *mut c_void,
            pp_dacl: *mut *mut c_void,
            pp_sacl: *mut *mut c_void,
            pp_security_descriptor: *mut *mut c_void,
        ) -> DWORD;
        pub fn EqualSid(p_sid1: *mut c_void, p_sid2: *mut c_void) -> BOOL;
        pub fn IsValidSid(p_sid: *mut c_void) -> BOOL;
        pub fn GetAclInformation(
            p_acl: *mut c_void,
            p_acl_information: *mut c_void,
            n_acl_information_length: DWORD,
            dw_acl_information_class: DWORD,
        ) -> BOOL;
        pub fn GetAce(
            p_acl: *mut c_void,
            dw_ace_index: DWORD,
            p_ace: *mut *mut c_void,
        ) -> BOOL;
        pub fn ConvertSidToStringSidW(sid: *mut c_void, string_sid: *mut *mut u16) -> BOOL;
        pub fn ConvertStringSidToSidW(string_sid: *const u16, sid: *mut *mut c_void) -> BOOL;
        pub fn ConvertStringSecurityDescriptorToSecurityDescriptorW(
            string_security_descriptor: *const u16,
            string_sd_revision: DWORD,
            security_descriptor: *mut *mut c_void,
            security_descriptor_size: *mut DWORD,
        ) -> BOOL;
    }
}

/// Windows volume-type and filesystem policy constants (cross-platform so policy decision
/// branches can be verified by deterministic unit tests on every host OS).
pub const WIN_DRIVE_UNKNOWN: u32 = 0;
pub const WIN_DRIVE_NO_ROOT_DIR: u32 = 1;
pub const WIN_DRIVE_REMOVABLE: u32 = 2;
pub const WIN_DRIVE_FIXED: u32 = 3;
pub const WIN_DRIVE_REMOTE: u32 = 4;
pub const WIN_DRIVE_CDROM: u32 = 5;
pub const WIN_DRIVE_RAMDISK: u32 = 6;
pub const WIN_FILE_PERSISTENT_ACLS: u32 = 0x0000_0008;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WindowsVolumeProbe {
    pub drive_root: String,
    pub drive_type: u32,
    pub fs_name: Option<String>,
    pub fs_flags: Option<u32>,
    pub query_error: Option<String>,
}

/// Enforce M3-A-R02 Windows persistent cache volume boundary:
/// only verifiable local fixed NTFS volumes with persistent ACLs are supported.
/// Mapped network drives (`DRIVE_REMOTE`), non-NTFS volumes, and query failures fail closed.
pub fn validate_windows_volume_policy(probe: &WindowsVolumeProbe) -> io::Result<()> {
    match probe.drive_type {
        WIN_DRIVE_FIXED => {}
        WIN_DRIVE_REMOTE => {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!(
                    "refusing mapped network drive '{}' (DRIVE_REMOTE) as persistent cache directory",
                    probe.drive_root
                ),
            ));
        }
        other => {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!(
                    "refusing non-fixed Windows drive '{}' (drive_type={}) as persistent cache directory",
                    probe.drive_root, other
                ),
            ));
        }
    }
    if let Some(ref err) = probe.query_error {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "refusing cache directory on '{}': volume information query failed ({})",
                probe.drive_root, err
            ),
        ));
    }
    let Some(ref fs_name) = probe.fs_name else {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "refusing cache directory on '{}': filesystem type could not be determined",
                probe.drive_root
            ),
        ));
    };
    if !fs_name.eq_ignore_ascii_case("NTFS") {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "refusing unsupported filesystem '{}' on '{}' (local NTFS required for persistent cache)",
                fs_name, probe.drive_root
            ),
        ));
    }
    let flags = probe.fs_flags.unwrap_or(0);
    if (flags & WIN_FILE_PERSISTENT_ACLS) == 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "refusing volume '{}' without FILE_PERSISTENT_ACLS support (flags=0x{:x})",
                probe.drive_root, flags
            ),
        ));
    }
    Ok(())
}

#[cfg(test)]
std::thread_local! {
    static TEST_MID_TMP_WRITE_HOOK: std::cell::RefCell<Option<Box<dyn Fn(&str)>>> =
        std::cell::RefCell::new(None);
}

#[cfg(test)]
pub fn set_test_mid_tmp_write_hook(hook: Option<Box<dyn Fn(&str)>>) {
    TEST_MID_TMP_WRITE_HOOK.with(|slot| {
        *slot.borrow_mut() = hook;
    });
}

#[cfg(test)]
fn invoke_test_mid_tmp_write_hook(tmp_name: &str) {
    TEST_MID_TMP_WRITE_HOOK.with(|slot| {
        if let Some(ref cb) = *slot.borrow() {
            cb(tmp_name);
        }
    });
}

#[cfg(all(windows, test))]
std::thread_local! {
    static TEST_WIN_VOLUME_PROBE_OVERRIDE: std::cell::RefCell<Option<WindowsVolumeProbe>> =
        std::cell::RefCell::new(None);
}

#[cfg(all(windows, test))]
pub fn set_test_win_volume_probe_override(probe: Option<WindowsVolumeProbe>) {
    TEST_WIN_VOLUME_PROBE_OVERRIDE.with(|slot| {
        *slot.borrow_mut() = probe;
    });
}

#[cfg(windows)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct WinDirId {
    vol_serial: u32,
    file_index: u64,
}

#[cfg(windows)]
fn to_wide_null(path: &Path) -> io::Result<Vec<u16>> {
    let mut wide: Vec<u16> = path.as_os_str().encode_wide().collect();
    if wide.is_empty() || wide.contains(&0) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "invalid empty or NUL-containing Windows path",
        ));
    }
    wide.push(0);
    Ok(wide)
}

#[cfg(windows)]
fn win_file_info_for_handle(handle: win_sys::HANDLE) -> io::Result<win_sys::BY_HANDLE_FILE_INFORMATION> {
    let mut info = win_sys::BY_HANDLE_FILE_INFORMATION::default();
    let ok = unsafe { win_sys::GetFileInformationByHandle(handle, &mut info) };
    if ok == 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(info)
}

#[cfg(windows)]
pub fn file_dev_ino(file: &File) -> (u64, u64) {
    let handle = file.as_raw_handle() as win_sys::HANDLE;
    match win_file_info_for_handle(handle) {
        Ok(info) => (
            info.dw_volume_serial_number as u64,
            ((info.n_file_index_high as u64) << 32) | (info.n_file_index_low as u64),
        ),
        Err(_) => (0, 0),
    }
}

#[cfg(windows)]
fn to_wide_str_null(s: &str) -> io::Result<Vec<u16>> {
    let mut wide: Vec<u16> = s.encode_utf16().collect();
    if wide.is_empty() || wide.contains(&0) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "invalid empty or NUL-containing Windows string",
        ));
    }
    wide.push(0);
    Ok(wide)
}

#[cfg(windows)]
struct WinLocalMem(*mut core::ffi::c_void);

#[cfg(windows)]
impl Drop for WinLocalMem {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe {
                let _ = win_sys::LocalFree(self.0);
            }
            self.0 = core::ptr::null_mut();
        }
    }
}

#[cfg(windows)]
struct WinHandleGuard(win_sys::HANDLE);

#[cfg(windows)]
impl Drop for WinHandleGuard {
    fn drop(&mut self) {
        if !self.0.is_null() && self.0 != win_sys::INVALID_HANDLE_VALUE {
            unsafe {
                let _ = win_sys::CloseHandle(self.0);
            }
            self.0 = core::ptr::null_mut();
        }
    }
}

#[cfg(windows)]
fn win_sid_to_string(sid: *mut core::ffi::c_void) -> io::Result<String> {
    if sid.is_null() || unsafe { win_sys::IsValidSid(sid) } == 0 {
        return Err(io::Error::new(io::ErrorKind::PermissionDenied, "invalid Windows SID"));
    }
    let mut wide_ptr: *mut u16 = core::ptr::null_mut();
    let ok = unsafe { win_sys::ConvertSidToStringSidW(sid, &mut wide_ptr) };
    if ok == 0 || wide_ptr.is_null() {
        return Err(io::Error::last_os_error());
    }
    let _guard = WinLocalMem(wide_ptr as *mut core::ffi::c_void);
    let mut len = 0usize;
    unsafe {
        while *wide_ptr.add(len) != 0 {
            len += 1;
            if len > 256 {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "unterminated Windows SID string",
                ));
            }
        }
        Ok(String::from_utf16_lossy(core::slice::from_raw_parts(wide_ptr, len)))
    }
}

#[cfg(windows)]
fn win_string_to_sid(sddl_sid: &str) -> io::Result<WinLocalMem> {
    let wide = to_wide_str_null(sddl_sid)?;
    let mut sid: *mut core::ffi::c_void = core::ptr::null_mut();
    let ok = unsafe { win_sys::ConvertStringSidToSidW(wide.as_ptr(), &mut sid) };
    if ok == 0 || sid.is_null() {
        return Err(io::Error::last_os_error());
    }
    Ok(WinLocalMem(sid))
}

#[cfg(windows)]
fn win_query_token_info_u64(token: win_sys::HANDLE, class: win_sys::DWORD) -> io::Result<Vec<u64>> {
    let mut needed: win_sys::DWORD = 0;
    let ok = unsafe {
        win_sys::GetTokenInformation(token, class, core::ptr::null_mut(), 0, &mut needed)
    };
    if ok != 0 || needed == 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("unexpected GetTokenInformation size probe for class {}", class),
        ));
    }
    let err = unsafe { win_sys::GetLastError() };
    if err != win_sys::ERROR_INSUFFICIENT_BUFFER {
        return Err(io::Error::from_raw_os_error(err as i32));
    }
    let words = ((needed as usize) + 7) / 8;
    let mut buf = vec![0u64; words.max(1)];
    let ok2 = unsafe {
        win_sys::GetTokenInformation(
            token,
            class,
            buf.as_mut_ptr() as *mut core::ffi::c_void,
            (buf.len() * 8) as win_sys::DWORD,
            &mut needed,
        )
    };
    if ok2 == 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(buf)
}

#[cfg(windows)]
struct WinTrustedSids {
    token_user_buf: Vec<u64>,
    token_owner_buf: Vec<u64>,
    user_sid_str: String,
    owner_sid_str: String,
    system_sid: WinLocalMem,
    admins_sid: WinLocalMem,
    creator_owner_sid: WinLocalMem,
}

#[cfg(windows)]
impl WinTrustedSids {
    fn current() -> io::Result<Self> {
        let mut token_raw: win_sys::HANDLE = core::ptr::null_mut();
        let ok = unsafe {
            win_sys::OpenProcessToken(
                win_sys::GetCurrentProcess(),
                win_sys::TOKEN_QUERY,
                &mut token_raw,
            )
        };
        if ok == 0 || token_raw.is_null() {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("OpenProcessToken failed: {}", io::Error::last_os_error()),
            ));
        }
        let _token_guard = WinHandleGuard(token_raw);
        let token_user_buf = win_query_token_info_u64(token_raw, win_sys::TOKEN_USER_CLASS)?;
        let token_owner_buf = win_query_token_info_u64(token_raw, win_sys::TOKEN_OWNER_CLASS)?;

        let user_sid_ptr =
            unsafe { (*(token_user_buf.as_ptr() as *const win_sys::TOKEN_USER)).user.sid };
        let owner_sid_ptr =
            unsafe { (*(token_owner_buf.as_ptr() as *const win_sys::TOKEN_OWNER)).owner };
        let user_sid_str = win_sid_to_string(user_sid_ptr)?;
        let owner_sid_str = win_sid_to_string(owner_sid_ptr)?;

        let system_sid = win_string_to_sid("S-1-5-18")?;
        let admins_sid = win_string_to_sid("S-1-5-32-544")?;
        let creator_owner_sid = win_string_to_sid("S-1-3-0")?;

        Ok(Self {
            token_user_buf,
            token_owner_buf,
            user_sid_str,
            owner_sid_str,
            system_sid,
            admins_sid,
            creator_owner_sid,
        })
    }

    fn user_sid(&self) -> *mut core::ffi::c_void {
        unsafe { (*(self.token_user_buf.as_ptr() as *const win_sys::TOKEN_USER)).user.sid }
    }

    fn owner_sid(&self) -> *mut core::ffi::c_void {
        unsafe { (*(self.token_owner_buf.as_ptr() as *const win_sys::TOKEN_OWNER)).owner }
    }

    fn is_trusted_owner(&self, sid: *mut core::ffi::c_void) -> bool {
        if sid.is_null() || unsafe { win_sys::IsValidSid(sid) } == 0 {
            return false;
        }
        unsafe {
            win_sys::EqualSid(sid, self.user_sid()) != 0
                || win_sys::EqualSid(sid, self.owner_sid()) != 0
        }
    }

    fn is_trusted_writer(&self, sid: *mut core::ffi::c_void, ace_flags: u8) -> bool {
        if sid.is_null() || unsafe { win_sys::IsValidSid(sid) } == 0 {
            return false;
        }
        unsafe {
            if win_sys::EqualSid(sid, self.user_sid()) != 0
                || win_sys::EqualSid(sid, self.owner_sid()) != 0
                || win_sys::EqualSid(sid, self.system_sid.0) != 0
                || win_sys::EqualSid(sid, self.admins_sid.0) != 0
            {
                return true;
            }
            // CREATOR OWNER (S-1-3-0) with INHERIT_ONLY_ACE grants no write access to existing
            // objects for other principals; it only assigns rights to newly created child owners.
            if (ace_flags & win_sys::INHERIT_ONLY_ACE) != 0
                && win_sys::EqualSid(sid, self.creator_owner_sid.0) != 0
            {
                return true;
            }
            false
        }
    }
}

#[cfg(windows)]
fn win_make_private_sd(for_dir: bool) -> io::Result<WinLocalMem> {
    let sids = WinTrustedSids::current()?;
    let flags = if for_dir { "OICI" } else { "" };
    let mut sddl = format!(
        "D:P(A;{flags};FA;;;{user})(A;{flags};FA;;;SY)(A;{flags};FA;;;BA)",
        flags = flags,
        user = sids.user_sid_str
    );
    if sids.owner_sid_str != sids.user_sid_str
        && sids.owner_sid_str != "S-1-5-18"
        && sids.owner_sid_str != "S-1-5-32-544"
    {
        sddl.push_str(&format!("(A;{};FA;;;{})", flags, sids.owner_sid_str));
    }
    let wide = to_wide_str_null(&sddl)?;
    let mut sd_ptr: *mut core::ffi::c_void = core::ptr::null_mut();
    let ok = unsafe {
        win_sys::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            wide.as_ptr(),
            win_sys::SDDL_REVISION_1,
            &mut sd_ptr,
            core::ptr::null_mut(),
        )
    };
    if ok == 0 || sd_ptr.is_null() {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "ConvertStringSecurityDescriptorToSecurityDescriptorW failed: {}",
                io::Error::last_os_error()
            ),
        ));
    }
    Ok(WinLocalMem(sd_ptr))
}

#[cfg(windows)]
fn win_verify_handle_security(handle: win_sys::HANDLE, label: &str) -> io::Result<()> {
    let sids = WinTrustedSids::current()?;
    let mut owner_sid: *mut core::ffi::c_void = core::ptr::null_mut();
    let mut dacl: *mut core::ffi::c_void = core::ptr::null_mut();
    let mut sd_ptr: *mut core::ffi::c_void = core::ptr::null_mut();

    let rc = unsafe {
        win_sys::GetSecurityInfo(
            handle,
            win_sys::SE_FILE_OBJECT,
            win_sys::OWNER_SECURITY_INFORMATION | win_sys::DACL_SECURITY_INFORMATION,
            &mut owner_sid,
            core::ptr::null_mut(),
            &mut dacl,
            core::ptr::null_mut(),
            &mut sd_ptr,
        )
    };
    if rc != win_sys::ERROR_SUCCESS {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("GetSecurityInfo failed on {} (win32 error {})", label, rc),
        ));
    }
    let _sd_guard = WinLocalMem(sd_ptr);

    if !sids.is_trusted_owner(owner_sid) {
        let actual = win_sid_to_string(owner_sid).unwrap_or_else(|_| "<invalid>".to_string());
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "untrusted owner SID '{}' on {} (expected user '{}' or owner '{}')",
                actual, label, sids.user_sid_str, sids.owner_sid_str
            ),
        ));
    }

    if dacl.is_null() {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("refusing NULL DACL (world-writable) on {}", label),
        ));
    }

    let mut acl_info = win_sys::ACL_SIZE_INFORMATION::default();
    let ok = unsafe {
        win_sys::GetAclInformation(
            dacl,
            &mut acl_info as *mut win_sys::ACL_SIZE_INFORMATION as *mut core::ffi::c_void,
            core::mem::size_of::<win_sys::ACL_SIZE_INFORMATION>() as win_sys::DWORD,
            win_sys::ACL_SIZE_INFORMATION_CLASS,
        )
    };
    if ok == 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "GetAclInformation failed on {}: {}",
                label,
                io::Error::last_os_error()
            ),
        ));
    }

    for idx in 0..acl_info.ace_count {
        let mut ace_ptr: *mut core::ffi::c_void = core::ptr::null_mut();
        let got = unsafe { win_sys::GetAce(dacl, idx, &mut ace_ptr) };
        if got == 0 || ace_ptr.is_null() {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("GetAce({}) failed on {}", idx, label),
            ));
        }
        let header = unsafe { *(ace_ptr as *const win_sys::ACE_HEADER) };
        match header.ace_type {
            win_sys::ACCESS_ALLOWED_ACE_TYPE => {
                if (header.ace_size as usize) < core::mem::size_of::<win_sys::ACCESS_ALLOWED_ACE>() {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("malformed ACE({}) on {}", idx, label),
                    ));
                }
                let ace = unsafe { &*(ace_ptr as *const win_sys::ACCESS_ALLOWED_ACE) };
                if (ace.mask & win_sys::UNTRUSTED_MODIFY_MASK) != 0 {
                    let sid = (&ace.sid_start as *const win_sys::DWORD) as *mut core::ffi::c_void;
                    if !sids.is_trusted_writer(sid, header.ace_flags) {
                        let sid_str =
                            win_sid_to_string(sid).unwrap_or_else(|_| "<invalid>".to_string());
                        let inherited = (header.ace_flags & win_sys::INHERITED_ACE) != 0;
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            format!(
                                "untrusted writable DACL ACE on {}: sid={} mask=0x{:08x} inherited={}",
                                label, sid_str, ace.mask, inherited
                            ),
                        ));
                    }
                }
            }
            win_sys::ACCESS_ALLOWED_OBJECT_ACE_TYPE
            | win_sys::ACCESS_ALLOWED_CALLBACK_ACE_TYPE
            | win_sys::ACCESS_ALLOWED_CALLBACK_OBJECT_ACE_TYPE => {
                if (header.ace_size as usize) >= 8 {
                    let mask = unsafe { *((ace_ptr as *const u8).add(4) as *const win_sys::DWORD) };
                    if (mask & win_sys::UNTRUSTED_MODIFY_MASK) != 0 {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            format!(
                                "untrusted extended allow ACE (type={}, mask=0x{:08x}) on {}",
                                header.ace_type, mask, label
                            ),
                        ));
                    }
                } else {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("malformed extended ACE({}) on {}", idx, label),
                    ));
                }
            }
            _ => {}
        }
    }
    Ok(())
}

#[cfg(windows)]
fn query_and_verify_windows_volume(drive_root: &str) -> io::Result<()> {
    #[cfg(test)]
    {
        let overridden = TEST_WIN_VOLUME_PROBE_OVERRIDE.with(|slot| slot.borrow().clone());
        if let Some(probe) = overridden {
            return validate_windows_volume_policy(&probe);
        }
    }

    let wide = to_wide_str_null(drive_root)?;
    let drive_type = unsafe { win_sys::GetDriveTypeW(wide.as_ptr()) };
    if drive_type != WIN_DRIVE_FIXED {
        let probe = WindowsVolumeProbe {
            drive_root: drive_root.to_string(),
            drive_type,
            fs_name: None,
            fs_flags: None,
            query_error: None,
        };
        return validate_windows_volume_policy(&probe);
    }

    let mut fs_name_buf = [0u16; 64];
    let mut fs_flags: win_sys::DWORD = 0;
    let ok = unsafe {
        win_sys::GetVolumeInformationW(
            wide.as_ptr(),
            core::ptr::null_mut(),
            0,
            core::ptr::null_mut(),
            core::ptr::null_mut(),
            &mut fs_flags,
            fs_name_buf.as_mut_ptr(),
            fs_name_buf.len() as win_sys::DWORD,
        )
    };
    let probe = if ok == 0 {
        WindowsVolumeProbe {
            drive_root: drive_root.to_string(),
            drive_type,
            fs_name: None,
            fs_flags: None,
            query_error: Some(io::Error::last_os_error().to_string()),
        }
    } else {
        let nul_pos = fs_name_buf.iter().position(|&c| c == 0).unwrap_or(fs_name_buf.len());
        let fs_name = String::from_utf16_lossy(&fs_name_buf[..nul_pos]);
        WindowsVolumeProbe {
            drive_root: drive_root.to_string(),
            drive_type,
            fs_name: Some(fs_name),
            fs_flags: Some(fs_flags),
            query_error: None,
        }
    };
    validate_windows_volume_policy(&probe)
}

#[cfg(windows)]
fn win_dir_identity_nofollow(path: &Path, label: &str) -> io::Result<WinDirId> {
    let wide = to_wide_null(path)?;
    let handle = unsafe {
        win_sys::CreateFileW(
            wide.as_ptr(),
            win_sys::READ_CONTROL,
            win_sys::FILE_SHARE_ALL,
            core::ptr::null_mut(),
            win_sys::OPEN_EXISTING,
            win_sys::FILE_FLAG_BACKUP_SEMANTICS | win_sys::FILE_FLAG_OPEN_REPARSE_POINT,
            core::ptr::null_mut(),
        )
    };
    if handle == win_sys::INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let _handle_guard = WinHandleGuard(handle);
    let info = win_file_info_for_handle(handle)?;
    if (info.dw_file_attributes & win_sys::FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("refusing reparse point / symlink / junction at {}", label),
        ));
    }
    if (info.dw_file_attributes & win_sys::FILE_ATTRIBUTE_DIRECTORY) == 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("{} is not a directory", label),
        ));
    }
    win_verify_handle_security(handle, label)?;
    Ok(WinDirId {
        vol_serial: info.dw_volume_serial_number,
        file_index: ((info.n_file_index_high as u64) << 32) | (info.n_file_index_low as u64),
    })
}

#[cfg(windows)]
fn win_open_or_create_dir_nofollow(path: &Path, create_missing: bool, label: &str) -> io::Result<WinDirId> {
    let wide = to_wide_null(path)?;
    let attrs = unsafe { win_sys::GetFileAttributesW(wide.as_ptr()) };
    if attrs == win_sys::INVALID_FILE_ATTRIBUTES {
        let err = unsafe { win_sys::GetLastError() };
        if err == win_sys::ERROR_FILE_NOT_FOUND || err == win_sys::ERROR_PATH_NOT_FOUND {
            if !create_missing {
                return Err(io::Error::from_raw_os_error(err as i32));
            }
            let sd = win_make_private_sd(true)?;
            let mut sa = win_sys::SECURITY_ATTRIBUTES {
                n_length: core::mem::size_of::<win_sys::SECURITY_ATTRIBUTES>() as win_sys::DWORD,
                lp_security_descriptor: sd.0,
                b_inherit_handle: 0,
            };
            let ok = unsafe {
                win_sys::CreateDirectoryW(
                    wide.as_ptr(),
                    &mut sa as *mut win_sys::SECURITY_ATTRIBUTES as *mut core::ffi::c_void,
                )
            };
            if ok == 0 {
                let cerr = unsafe { win_sys::GetLastError() };
                if cerr != win_sys::ERROR_ALREADY_EXISTS {
                    return Err(io::Error::from_raw_os_error(cerr as i32));
                }
            }
        } else {
            return Err(io::Error::from_raw_os_error(err as i32));
        }
    } else {
        if (attrs & win_sys::FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("refusing reparse point / symlink / junction at {}", label),
            ));
        }
        if (attrs & win_sys::FILE_ATTRIBUTE_DIRECTORY) == 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("{} is not a directory", label),
            ));
        }
    }
    win_dir_identity_nofollow(path, label)
}

#[cfg(windows)]
fn walk_and_verify_root_windows(cache_root: &Path, create_missing: bool) -> io::Result<(PathBuf, WinDirId)> {
    validate_cache_root_path(cache_root)?;
    let abs = if cache_root.is_absolute() {
        cache_root.to_path_buf()
    } else {
        std::env::current_dir()?.join(cache_root)
    };
    validate_cache_root_path(&abs)?;

    let mut cur = PathBuf::new();
    let mut normal_comps: Vec<std::ffi::OsString> = Vec::new();
    let mut drive_root: Option<String> = None;
    let mut saw_root = false;

    for comp in abs.components() {
        match comp {
            Component::Prefix(p) => {
                match p.kind() {
                    Prefix::Disk(letter) | Prefix::VerbatimDisk(letter) => {
                        drive_root = Some(format!("{}:\\", (letter as char).to_ascii_uppercase()));
                        cur.push(p.as_os_str());
                    }
                    Prefix::UNC(_, _) | Prefix::VerbatimUNC(_, _) => {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            "refusing UNC/network share path as persistent cache directory",
                        ));
                    }
                    _ => {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            "unsupported Windows path prefix for cache directory",
                        ));
                    }
                }
            }
            Component::RootDir => {
                saw_root = true;
                cur.push(comp.as_os_str());
            }
            Component::CurDir => {}
            Component::Normal(name) => {
                normal_comps.push(name.to_os_string());
            }
            Component::ParentDir => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "cache directory path must not contain '..'",
                ));
            }
        }
    }

    let Some(drive_root_str) = drive_root else {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "refusing non-rooted or filesystem root path as cache directory",
        ));
    };
    if !saw_root || normal_comps.is_empty() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "refusing non-rooted or filesystem root path as cache directory",
        ));
    }

    // M3-A-R02: Enforce verifiable local fixed NTFS volume with persistent ACLs BEFORE touching disk.
    query_and_verify_windows_volume(&drive_root_str)?;

    let mut creating = false;
    let total = normal_comps.len();
    for (idx, comp) in normal_comps.iter().enumerate() {
        cur.push(comp);
        let role = if idx + 1 == total { "leaf" } else { "ancestor" };
        let label = format!("{} component '{}'", role, comp.to_string_lossy());
        let wide = to_wide_null(&cur)?;
        if !creating {
            let attrs = unsafe { win_sys::GetFileAttributesW(wide.as_ptr()) };
            if attrs != win_sys::INVALID_FILE_ATTRIBUTES {
                if (attrs & win_sys::FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("refusing reparse point / symlink / junction in cache path ({})", label),
                    ));
                }
                if (attrs & win_sys::FILE_ATTRIBUTE_DIRECTORY) == 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidInput,
                        format!("cache path {} is not a directory", label),
                    ));
                }
            } else {
                let err = unsafe { win_sys::GetLastError() };
                if err == win_sys::ERROR_FILE_NOT_FOUND || err == win_sys::ERROR_PATH_NOT_FOUND {
                    if !create_missing {
                        return Err(io::Error::from_raw_os_error(err as i32));
                    }
                    // All existing ancestors verified free of reparse points before creating any directory!
                    creating = true;
                    let _ = win_open_or_create_dir_nofollow(&cur, true, &label)?;
                } else {
                    return Err(io::Error::from_raw_os_error(err as i32));
                }
            }
        } else {
            let _ = win_open_or_create_dir_nofollow(&cur, true, &label)?;
        }
    }

    let root_id = win_dir_identity_nofollow(&cur, "cache_root")?;
    Ok((cur, root_id))
}

#[cfg(windows)]
fn win_verify_regular_file_info(
    info: &win_sys::BY_HANDLE_FILE_INFORMATION,
    label: &str,
) -> io::Result<()> {
    if (info.dw_file_attributes & win_sys::FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("refusing reparse point / symlink cache file: {}", label),
        ));
    }
    if (info.dw_file_attributes & win_sys::FILE_ATTRIBUTE_DIRECTORY) != 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("cache file is a directory: {}", label),
        ));
    }
    if info.n_number_of_links > 1 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("refusing multi-hardlink cache file: {}", label),
        ));
    }
    Ok(())
}

#[cfg(windows)]
fn win_stat_private_file(path: &Path, label: &str) -> io::Result<win_sys::BY_HANDLE_FILE_INFORMATION> {
    let wide = to_wide_null(path)?;
    let handle = unsafe {
        win_sys::CreateFileW(
            wide.as_ptr(),
            win_sys::READ_CONTROL,
            win_sys::FILE_SHARE_ALL,
            core::ptr::null_mut(),
            win_sys::OPEN_EXISTING,
            win_sys::FILE_FLAG_OPEN_REPARSE_POINT,
            core::ptr::null_mut(),
        )
    };
    if handle == win_sys::INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let _handle_guard = WinHandleGuard(handle);
    let info = win_file_info_for_handle(handle)?;
    win_verify_regular_file_info(&info, label)?;
    win_verify_handle_security(handle, label)?;
    Ok(info)
}

/// Validate a 64-char lowercase hex SHA-256 key so it can never escape a directory.
pub fn is_valid_hex_key(key: &str) -> bool {
    key.len() == 64 && key.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

/// Validate a single safe filename component (no '/', '\\', NUL, ".", "..").
pub fn is_safe_filename(name: &str) -> bool {
    !name.is_empty()
        && name != "."
        && name != ".."
        && !name.contains('/')
        && !name.contains('\\')
        && !name.contains('\0')
}

/// Reject empty paths, NUL bytes, or `..` traversal components.
pub fn validate_cache_root_path(path: &Path) -> io::Result<()> {
    let s = path.to_string_lossy();
    if s.is_empty() || s.contains('\0') {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid cache directory path"));
    }
    for comp in path.components() {
        if matches!(comp, Component::ParentDir) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "cache directory path must not contain '..'",
            ));
        }
    }
    Ok(())
}

#[cfg(unix)]
fn cstr_from_bytes(b: &[u8]) -> io::Result<CString> {
    CString::new(b).map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "NUL byte in path component"))
}

#[cfg(unix)]
fn open_dir_nofollow(parent_fd: RawFd, name: &[u8]) -> io::Result<File> {
    let cname = cstr_from_bytes(name)?;
    let fd = unsafe {
        unix_sys::openat(
            parent_fd,
            cname.as_ptr() as *const u8,
            unix_sys::O_RDONLY | unix_sys::O_DIRECTORY | unix_sys::O_NOFOLLOW | unix_sys::O_CLOEXEC,
        )
    };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(unsafe { File::from_raw_fd(fd) })
}

#[cfg(unix)]
fn readlink_at_str(parent_fd: RawFd, name: &[u8]) -> io::Result<String> {
    let cname = cstr_from_bytes(name)?;
    let mut buf = vec![0u8; 4096];
    let n = unsafe {
        unix_sys::readlinkat(
            parent_fd,
            cname.as_ptr() as *const u8,
            buf.as_mut_ptr(),
            buf.len(),
        )
    };
    if n < 0 {
        return Err(io::Error::last_os_error());
    }
    buf.truncate(n as usize);
    Ok(String::from_utf8_lossy(&buf).into_owned())
}

/// On macOS, `/var`, `/tmp`, and `/etc` are root-owned OS-standard symlinks pointing to
/// `private/var`, `private/tmp`, and `private/etc`. Only those exact depth-0 root-owned
/// system aliases are permitted; EVERY other symlink in any ancestor or leaf is rejected.
#[cfg(unix)]
fn try_step_trusted_macos_system_alias(root_fd: RawFd, comp: &[u8]) -> io::Result<Option<File>> {
    #[cfg(target_os = "macos")]
    {
        let expected_priv_child: Option<&[u8]> = match comp {
            b"var" => Some(b"var"),
            b"tmp" => Some(b"tmp"),
            b"etc" => Some(b"etc"),
            _ => None,
        };
        let Some(priv_child) = expected_priv_child else {
            return Ok(None);
        };
        // Verify root-owned symlink pointing strictly to "private/<child>"
        let top_path = Path::new("/").join(std::str::from_utf8(comp).unwrap_or(""));
        let lmeta = fs::symlink_metadata(&top_path)?;
        if !lmeta.file_type().is_symlink() || lmeta.uid() != 0 {
            return Ok(None);
        }
        let target = readlink_at_str(root_fd, comp)?;
        let expected_target = format!("private/{}", std::str::from_utf8(priv_child).unwrap_or(""));
        if target != expected_target && target != format!("/{}", expected_target) {
            return Ok(None);
        }
        // Step strictly via O_NOFOLLOW through / -> private -> <child> and verify root ownership.
        let priv_dir = open_dir_nofollow(root_fd, b"private")?;
        let pmeta = priv_dir.metadata()?;
        if !pmeta.is_dir() || pmeta.uid() != 0 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "untrusted /private directory metadata",
            ));
        }
        let child_dir = open_dir_nofollow(priv_dir.as_raw_fd(), priv_child)?;
        let cmeta = child_dir.metadata()?;
        if !cmeta.is_dir() || cmeta.uid() != 0 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "untrusted /private system directory metadata",
            ));
        }
        Ok(Some(child_dir))
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = (root_fd, comp);
        Ok(None)
    }
}

#[cfg(unix)]
fn make_absolute_components(path: &Path) -> io::Result<(PathBuf, Vec<Vec<u8>>)> {
    validate_cache_root_path(path)?;
    let abs = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir()?.join(path)
    };
    validate_cache_root_path(&abs)?;
    let mut comps = Vec::new();
    for c in abs.components() {
        match c {
            Component::RootDir => {}
            Component::CurDir => {}
            Component::Normal(os) => comps.push(os.as_bytes().to_vec()),
            Component::ParentDir | Component::Prefix(_) => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "unsupported path component in cache directory",
                ));
            }
        }
    }
    if comps.is_empty() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "refusing filesystem root '/' as cache directory",
        ));
    }
    Ok((abs, comps))
}

#[cfg(unix)]
fn enforce_private_dir_fd(dir: &File, label: &str) -> io::Result<(u64, u64)> {
    let meta = dir.metadata()?;
    if !meta.is_dir() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("{} is not a directory", label),
        ));
    }
    let euid = unsafe { unix_sys::geteuid() };
    if meta.uid() != euid {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("{} not owned by current user", label),
        ));
    }
    let mode = meta.mode() & 0o777;
    if (mode & 0o077) != 0 {
        let rc = unsafe { unix_sys::fchmod(dir.as_raw_fd(), 0o700) };
        if rc != 0 {
            return Err(io::Error::last_os_error());
        }
        let post = dir.metadata()?;
        if (post.mode() & 0o077) != 0 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("failed to enforce 0700 on {}", label),
            ));
        }
    }
    Ok((meta.dev(), meta.ino()))
}

/// Open or create (born 0700 via mkdirat) a direct child directory under an already-verified parent FD.
#[cfg(unix)]
fn open_or_create_private_child(parent_fd: RawFd, name: &[u8], label: &str) -> io::Result<(File, u64, u64)> {
    match open_dir_nofollow(parent_fd, name) {
        Ok(f) => {
            let (dev, ino) = enforce_private_dir_fd(&f, label)?;
            Ok((f, dev, ino))
        }
        Err(e) if e.raw_os_error() == Some(unix_sys::ENOENT) => {
            let cname = cstr_from_bytes(name)?;
            let rc = unsafe { unix_sys::mkdirat(parent_fd, cname.as_ptr() as *const u8, 0o700) };
            if rc != 0 {
                let err = io::Error::last_os_error();
                if err.raw_os_error() != Some(unix_sys::EEXIST) {
                    return Err(err);
                }
            }
            let f = open_dir_nofollow(parent_fd, name).map_err(|oe| {
                if oe.raw_os_error() == Some(unix_sys::ELOOP) || oe.raw_os_error() == Some(unix_sys::ENOTDIR) {
                    io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("refusing symlink or non-directory at {}", label),
                    )
                } else {
                    oe
                }
            })?;
            let (dev, ino) = enforce_private_dir_fd(&f, label)?;
            Ok((f, dev, ino))
        }
        Err(e) if e.raw_os_error() == Some(unix_sys::ELOOP) || e.raw_os_error() == Some(unix_sys::ENOTDIR) => {
            // Distinguish symlink from non-directory for crisp diagnostics
            if readlink_at_str(parent_fd, name).is_ok() {
                Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    format!("refusing symlinked cache directory component: {}", label),
                ))
            } else {
                Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!("cache path component is not a directory: {}", label),
                ))
            }
        }
        Err(e) => Err(e),
    }
}

/// Walk `cache_root` strictly from `/` using `openat(..., O_NOFOLLOW | O_DIRECTORY)`.
/// Rejects ANY symlink in ancestors or leaf (except macOS depth-0 root-owned /var, /tmp, /etc).
/// When `create_missing == true`, missing trailing components are created with `mkdirat(..., 0o700)`
/// ONLY AFTER all existing ancestors are verified non-symlinks.
#[cfg(unix)]
fn walk_and_verify_root(cache_root: &Path, create_missing: bool) -> io::Result<(PathBuf, File, u64, u64)> {
    let (abs_path, comps) = make_absolute_components(cache_root)?;
    let root_c = CString::new("/").unwrap();
    let rfd = unsafe {
        unix_sys::open(
            root_c.as_ptr() as *const u8,
            unix_sys::O_RDONLY | unix_sys::O_DIRECTORY | unix_sys::O_CLOEXEC,
        )
    };
    if rfd < 0 {
        return Err(io::Error::last_os_error());
    }
    let mut cur_dir = unsafe { File::from_raw_fd(rfd) };
    let mut creating = false;

    for (idx, comp) in comps.iter().enumerate() {
        let comp_str = String::from_utf8_lossy(comp);
        if !creating {
            match open_dir_nofollow(cur_dir.as_raw_fd(), comp) {
                Ok(next) => {
                    cur_dir = next;
                }
                Err(e) if e.raw_os_error() == Some(unix_sys::ELOOP) || e.raw_os_error() == Some(unix_sys::ENOTDIR) => {
                    // Check trusted macOS depth-0 system alias (/var, /tmp, /etc)
                    if idx == 0 {
                        if let Some(trusted_next) = try_step_trusted_macos_system_alias(cur_dir.as_raw_fd(), comp)? {
                            cur_dir = trusted_next;
                            continue;
                        }
                    }
                    if readlink_at_str(cur_dir.as_raw_fd(), comp).is_ok() {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            format!(
                                "refusing symlink in cache path ({} component '{}')",
                                if idx + 1 == comps.len() { "leaf" } else { "ancestor" },
                                comp_str
                            ),
                        ));
                    }
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidInput,
                        format!("cache path component '{}' is not a directory", comp_str),
                    ));
                }
                Err(e) if e.raw_os_error() == Some(unix_sys::ENOENT) => {
                    if !create_missing {
                        return Err(e);
                    }
                    // All prior existing ancestors have been verified symlink-free!
                    // Create this component born-0700 via mkdirat.
                    creating = true;
                    let (next, _, _) = open_or_create_private_child(cur_dir.as_raw_fd(), comp, &comp_str)?;
                    cur_dir = next;
                }
                Err(e) => return Err(e),
            }
        } else {
            let (next, _, _) = open_or_create_private_child(cur_dir.as_raw_fd(), comp, &comp_str)?;
            cur_dir = next;
        }
    }

    // Verify leaf `cache_root` ownership & 0700 privacy
    let (dev, ino) = enforce_private_dir_fd(&cur_dir, "cache_root")?;
    Ok((abs_path, cur_dir, dev, ino))
}

/// An opened, FD-pinned handle to the verified product namespace `fpga_analyzer_yosys_l2_v3`.
/// All subsequent file operations (read, atomic write, rename, unlink, flock) are anchored to
/// these verified directory FDs and re-checked against `(dev, ino)` to defeat check-then-replace TOCTOU.
pub struct VerifiedNamespace {
    pub cache_root_abs: PathBuf,
    pub ns_path: PathBuf,
    #[cfg(unix)]
    root_dev: u64,
    #[cfg(unix)]
    root_ino: u64,
    #[cfg(unix)]
    ns_dev: u64,
    #[cfg(unix)]
    ns_ino: u64,
    #[cfg(unix)]
    pub ns_dir: File,
    #[cfg(unix)]
    pub tools_dir: File,
    #[cfg(unix)]
    pub entries_dir: File,
    #[cfg(unix)]
    pub hints_dir: File,
    #[cfg(unix)]
    pub locks_dir: File,
    #[cfg(unix)]
    pub tmp_dir: File,
    #[cfg(windows)]
    root_id: WinDirId,
    #[cfg(windows)]
    ns_id: WinDirId,
    #[cfg(windows)]
    tools_id: WinDirId,
    #[cfg(windows)]
    entries_id: WinDirId,
    #[cfg(windows)]
    hints_id: WinDirId,
    #[cfg(windows)]
    locks_id: WinDirId,
    #[cfg(windows)]
    tmp_id: WinDirId,
}

impl VerifiedNamespace {
    /// Open (and create if absent) the verified private namespace, enforcing full ancestor symlink
    /// checks and born-0700 / born-0600 permissions.
    pub fn open_or_create(cache_root: &Path) -> io::Result<Self> {
        #[cfg(unix)]
        {
            let (cache_root_abs, root_dir, root_dev, root_ino) = walk_and_verify_root(cache_root, true)?;
            let (ns_dir, ns_dev, ns_ino) = open_or_create_private_child(
                root_dir.as_raw_fd(),
                NAMESPACE_DIR_NAME.as_bytes(),
                NAMESPACE_DIR_NAME,
            )?;
            let (tools_dir, _, _) = open_or_create_private_child(ns_dir.as_raw_fd(), b"tools", "tools")?;
            let (entries_dir, _, _) = open_or_create_private_child(ns_dir.as_raw_fd(), b"entries", "entries")?;
            let (hints_dir, _, _) = open_or_create_private_child(ns_dir.as_raw_fd(), b"hints", "hints")?;
            let (locks_dir, _, _) = open_or_create_private_child(ns_dir.as_raw_fd(), b"locks", "locks")?;
            let (tmp_dir, _, _) = open_or_create_private_child(ns_dir.as_raw_fd(), b"tmp", "tmp")?;

            let ns_path = cache_root_abs.join(NAMESPACE_DIR_NAME);
            let ns = Self {
                cache_root_abs,
                ns_path,
                root_dev,
                root_ino,
                ns_dev,
                ns_ino,
                ns_dir,
                tools_dir,
                entries_dir,
                hints_dir,
                locks_dir,
                tmp_dir,
            };

            // Create marker file born-0600 if missing
            if ns.stat_file_at(&ns.ns_dir, NAMESPACE_MARKER_NAME).is_err() {
                let _ = ns.write_private_file_atomic_at(
                    &ns.ns_dir,
                    NAMESPACE_MARKER_NAME,
                    b"fpga_analyzer_yosys_l2_v3\n",
                    "marker",
                );
            }
            Ok(ns)
        }
        #[cfg(windows)]
        {
            let (cache_root_abs, root_id) = walk_and_verify_root_windows(cache_root, true)?;
            let ns_path = cache_root_abs.join(NAMESPACE_DIR_NAME);
            let ns_id = win_open_or_create_dir_nofollow(&ns_path, true, NAMESPACE_DIR_NAME)?;
            let tools_id = win_open_or_create_dir_nofollow(&ns_path.join("tools"), true, "tools")?;
            let entries_id = win_open_or_create_dir_nofollow(&ns_path.join("entries"), true, "entries")?;
            let hints_id = win_open_or_create_dir_nofollow(&ns_path.join("hints"), true, "hints")?;
            let locks_id = win_open_or_create_dir_nofollow(&ns_path.join("locks"), true, "locks")?;
            let tmp_id = win_open_or_create_dir_nofollow(&ns_path.join("tmp"), true, "tmp")?;

            let ns = Self {
                cache_root_abs,
                ns_path,
                root_id,
                ns_id,
                tools_id,
                entries_id,
                hints_id,
                locks_id,
                tmp_id,
            };

            if ns.stat_file_at("", NAMESPACE_MARKER_NAME).is_err() {
                let _ = ns.write_private_file_atomic_at(
                    "",
                    NAMESPACE_MARKER_NAME,
                    b"fpga_analyzer_yosys_l2_v3\n",
                    "marker",
                );
            }
            Ok(ns)
        }
        #[cfg(all(not(unix), not(windows)))]
        {
            let _ = cache_root;
            Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "persistent cache namespace security is unsupported on this platform",
            ))
        }
    }

    /// Re-walk `cache_root_abs` and `NAMESPACE_DIR_NAME` without following symlinks/reparse points
    /// and verify that the filesystem path still points to the EXACT identity pinned at open time.
    /// Deterministically detects check-then-replace directory swap attacks!
    pub fn verify_still_bound(&self) -> io::Result<()> {
        #[cfg(unix)]
        {
            let (_, cur_root, rdev, rino) = walk_and_verify_root(&self.cache_root_abs, false)?;
            if rdev != self.root_dev || rino != self.root_ino {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "cache root identity changed after verification (directory replaced)",
                ));
            }
            let cur_ns = open_dir_nofollow(cur_root.as_raw_fd(), NAMESPACE_DIR_NAME.as_bytes()).map_err(|_| {
                io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "cache namespace directory replaced or removed after verification",
                )
            })?;
            let (ndev, nino) = enforce_private_dir_fd(&cur_ns, NAMESPACE_DIR_NAME)?;
            if ndev != self.ns_dev || nino != self.ns_ino {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "cache namespace identity changed after verification (directory replaced)",
                ));
            }
            Ok(())
        }
        #[cfg(windows)]
        {
            let (_, cur_root_id) = walk_and_verify_root_windows(&self.cache_root_abs, false)?;
            if cur_root_id != self.root_id {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "cache root identity changed after verification (directory replaced)",
                ));
            }
            let cur_ns_id = win_dir_identity_nofollow(&self.ns_path, NAMESPACE_DIR_NAME).map_err(|e| {
                io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    format!("cache namespace directory replaced or invalid: {}", e),
                )
            })?;
            if cur_ns_id != self.ns_id {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "cache namespace identity changed after verification (directory replaced)",
                ));
            }
            for (sub, expected_id) in [
                ("tools", self.tools_id),
                ("entries", self.entries_id),
                ("hints", self.hints_id),
                ("locks", self.locks_id),
                ("tmp", self.tmp_id),
            ] {
                let cur_sub_id = win_dir_identity_nofollow(&self.ns_path.join(sub), sub).map_err(|e| {
                    io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("cache subdir '{}' replaced or invalid: {}", sub, e),
                    )
                })?;
                if cur_sub_id != expected_id {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("cache subdir '{}' identity changed after verification", sub),
                    ));
                }
            }
            Ok(())
        }
        #[cfg(all(not(unix), not(windows)))]
        {
            Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "persistent cache namespace verification is unsupported on this platform",
            ))
        }
    }

    #[cfg(windows)]
    fn resolve_subdir_path(&self, subdir: &str, filename: &str) -> io::Result<PathBuf> {
        if !is_safe_filename(filename) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "unsafe filename"));
        }
        let base = match subdir {
            "" => self.ns_path.clone(),
            "tools" | "entries" | "hints" | "locks" | "tmp" => self.ns_path.join(subdir),
            _ => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!("invalid cache subdir '{}'", subdir),
                ));
            }
        };
        Ok(base.join(filename))
    }

    #[cfg(windows)]
    pub fn stat_file_at(&self, subdir: &str, filename: &str) -> io::Result<u64> {
        self.verify_still_bound()?;
        let path = self.resolve_subdir_path(subdir, filename)?;
        let info = win_stat_private_file(&path, filename)?;
        Ok(((info.n_file_size_high as u64) << 32) | (info.n_file_size_low as u64))
    }

    #[cfg(unix)]
    pub fn stat_file_at(&self, dir: &File, filename: &str) -> io::Result<fs::Metadata> {
        if !is_safe_filename(filename) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "unsafe filename"));
        }
        let cname = cstr_from_bytes(filename.as_bytes())?;
        let fd = unsafe {
            unix_sys::openat(
                dir.as_raw_fd(),
                cname.as_ptr() as *const u8,
                unix_sys::O_RDONLY | unix_sys::O_NOFOLLOW | unix_sys::O_CLOEXEC,
            )
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let f = unsafe { File::from_raw_fd(fd) };
        let meta = f.metadata()?;
        let euid = unsafe { unix_sys::geteuid() };
        if !meta.is_file() || meta.uid() != euid || meta.nlink() > 1 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "untrusted cache file metadata",
            ));
        }
        Ok(meta)
    }

    /// Open and read an existing cache file anchored to a verified directory FD,
    /// enforcing O_NOFOLLOW, owner match, single hardlink, regular file, and length cap BEFORE allocation.
    #[cfg(unix)]
    pub fn read_private_file_bounded_at(&self, dir: &File, filename: &str, max_bytes: u64) -> io::Result<Vec<u8>> {
        if !is_safe_filename(filename) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "unsafe filename"));
        }
        let cname = cstr_from_bytes(filename.as_bytes())?;
        let fd = unsafe {
            unix_sys::openat(
                dir.as_raw_fd(),
                cname.as_ptr() as *const u8,
                unix_sys::O_RDONLY | unix_sys::O_NOFOLLOW | unix_sys::O_CLOEXEC,
            )
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let mut f = unsafe { File::from_raw_fd(fd) };
        let meta = f.metadata()?;
        if !meta.is_file() {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "cache entry is not a regular file"));
        }
        let euid = unsafe { unix_sys::geteuid() };
        if meta.uid() != euid {
            return Err(io::Error::new(io::ErrorKind::PermissionDenied, "cache file owner mismatch"));
        }
        if meta.nlink() > 1 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "refusing multi-hardlink cache file",
            ));
        }
        let len = meta.len();
        if len > max_bytes {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("cache file size {} exceeds limit {}", len, max_bytes),
            ));
        }
        let mut buf = Vec::with_capacity(len as usize);
        let mut limited = Read::by_ref(&mut f).take(max_bytes.saturating_add(1));
        limited.read_to_end(&mut buf)?;
        if (buf.len() as u64) > max_bytes {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "cache file grew beyond configured limit during read",
            ));
        }
        Ok(buf)
    }

    #[cfg(windows)]
    pub fn read_private_file_bounded_at(&self, subdir: &str, filename: &str, max_bytes: u64) -> io::Result<Vec<u8>> {
        self.verify_still_bound()?;
        let path = self.resolve_subdir_path(subdir, filename)?;
        let wide = to_wide_null(&path)?;
        let handle = unsafe {
            win_sys::CreateFileW(
                wide.as_ptr(),
                win_sys::GENERIC_READ | win_sys::READ_CONTROL,
                win_sys::FILE_SHARE_ALL,
                core::ptr::null_mut(),
                win_sys::OPEN_EXISTING,
                win_sys::FILE_FLAG_OPEN_REPARSE_POINT,
                core::ptr::null_mut(),
            )
        };
        if handle == win_sys::INVALID_HANDLE_VALUE {
            return Err(io::Error::last_os_error());
        }
        let mut f = unsafe { File::from_raw_handle(handle as RawHandle) };
        let raw_h = f.as_raw_handle() as win_sys::HANDLE;
        let info = win_file_info_for_handle(raw_h)?;
        win_verify_regular_file_info(&info, filename)?;
        win_verify_handle_security(raw_h, filename)?;
        let len = ((info.n_file_size_high as u64) << 32) | (info.n_file_size_low as u64);
        if len > max_bytes {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("cache file size {} exceeds limit {}", len, max_bytes),
            ));
        }
        let mut buf = Vec::with_capacity(len as usize);
        Read::by_ref(&mut f)
            .take(max_bytes.saturating_add(1))
            .read_to_end(&mut buf)?;
        if (buf.len() as u64) > max_bytes {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "cache file grew beyond configured limit during read",
            ));
        }
        Ok(buf)
    }

    #[cfg(all(not(unix), not(windows)))]
    pub fn read_private_file_bounded_at(&self, _subdir: &str, _filename: &str, _max_bytes: u64) -> io::Result<Vec<u8>> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "persistent cache read is unsupported on this platform",
        ))
    }

    /// Create a temp file born-0600 inside `tmp_dir` via `openat(O_CREAT|O_EXCL|O_NOFOLLOW, 0600)`,
    /// verify the namespace is still bound to the original `(dev, ino)`, and atomically `renameat`
    /// onto `dest_dir/dest_name`.
    #[cfg(unix)]
    pub fn write_private_file_atomic_at(
        &self,
        dest_dir: &File,
        dest_name: &str,
        bytes: &[u8],
        tmp_tag: &str,
    ) -> io::Result<()> {
        if !is_safe_filename(dest_name) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "unsafe dest filename"));
        }
        // Re-check path identity before publishing so check-then-replace swaps fail closed!
        self.verify_still_bound()?;

        // Reject if existing target is a symlink or multi-hardlink file
        match self.stat_file_at(dest_dir, dest_name) {
            Ok(_) => {}
            Err(e) if e.raw_os_error() == Some(unix_sys::ENOENT) => {}
            Err(e) => return Err(e),
        }

        let pid = std::process::id();
        let nonce = TEMP_NONCE.fetch_add(1, Ordering::Relaxed);
        let tmp_name = format!("tmp_{}_{}_{}.part", tmp_tag, pid, nonce);
        let ctmp = cstr_from_bytes(tmp_name.as_bytes())?;
        let cdest = cstr_from_bytes(dest_name.as_bytes())?;

        // Born-0600 creation (umask can only remove bits, never add group/other bits!)
        let fd = unsafe {
            unix_sys::openat(
                self.tmp_dir.as_raw_fd(),
                ctmp.as_ptr() as *const u8,
                unix_sys::O_WRONLY | unix_sys::O_CREAT | unix_sys::O_EXCL | unix_sys::O_NOFOLLOW | unix_sys::O_CLOEXEC,
                0o600u32,
            )
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let mut f = unsafe { File::from_raw_fd(fd) };
        let meta = f.metadata()?;
        let euid = unsafe { unix_sys::geteuid() };
        if !meta.is_file() || meta.uid() != euid || (meta.mode() & 0o077) != 0 {
            drop(f);
            let _ = unsafe { unix_sys::unlinkat(self.tmp_dir.as_raw_fd(), ctmp.as_ptr() as *const u8, 0) };
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "created temp file failed 0600 owner verification",
            ));
        }

        #[cfg(test)]
        let write_res = if tmp_tag.starts_with("entry_") && bytes.len() >= 2 {
            let split = bytes.len() / 2;
            f.write_all(&bytes[..split]).and_then(|()| f.flush()).and_then(|()| {
                invoke_test_mid_tmp_write_hook(&tmp_name);
                f.write_all(&bytes[split..]).and_then(|()| f.flush())
            })
        } else {
            f.write_all(bytes).and_then(|()| f.flush())
        };
        #[cfg(not(test))]
        let write_res = f.write_all(bytes).and_then(|()| f.flush());

        if let Err(e) = write_res {
            drop(f);
            let _ = unsafe { unix_sys::unlinkat(self.tmp_dir.as_raw_fd(), ctmp.as_ptr() as *const u8, 0) };
            return Err(e);
        }
        drop(f);

        // Final identity check immediately before renameat
        if let Err(e) = self.verify_still_bound() {
            let _ = unsafe { unix_sys::unlinkat(self.tmp_dir.as_raw_fd(), ctmp.as_ptr() as *const u8, 0) };
            return Err(e);
        }

        let rc = unsafe {
            unix_sys::renameat(
                self.tmp_dir.as_raw_fd(),
                ctmp.as_ptr() as *const u8,
                dest_dir.as_raw_fd(),
                cdest.as_ptr() as *const u8,
            )
        };
        if rc != 0 {
            let err = io::Error::last_os_error();
            let _ = unsafe { unix_sys::unlinkat(self.tmp_dir.as_raw_fd(), ctmp.as_ptr() as *const u8, 0) };
            return Err(err);
        }
        Ok(())
    }

    #[cfg(windows)]
    pub fn write_private_file_atomic_at(
        &self,
        subdir: &str,
        dest_name: &str,
        bytes: &[u8],
        tmp_tag: &str,
    ) -> io::Result<()> {
        self.verify_still_bound()?;
        let dest_path = self.resolve_subdir_path(subdir, dest_name)?;

        // Reject if existing destination is a reparse point, directory, hardlink, or read-only file.
        match win_stat_private_file(&dest_path, dest_name) {
            Ok(info) => {
                if (info.dw_file_attributes & win_sys::FILE_ATTRIBUTE_READONLY) != 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("destination cache file '{}' is read-only", dest_name),
                    ));
                }
            }
            Err(e) if e.kind() == io::ErrorKind::NotFound => {}
            Err(e) => return Err(e),
        }

        let pid = std::process::id();
        let nonce = TEMP_NONCE.fetch_add(1, Ordering::Relaxed);
        let tmp_name = format!("tmp_{}_{}_{}.part", tmp_tag, pid, nonce);
        let tmp_path = self.resolve_subdir_path("tmp", &tmp_name)?;
        let tmp_wide = to_wide_null(&tmp_path)?;
        let dest_wide = to_wide_null(&dest_path)?;

        let sd = win_make_private_sd(false)?;
        let mut sa = win_sys::SECURITY_ATTRIBUTES {
            n_length: core::mem::size_of::<win_sys::SECURITY_ATTRIBUTES>() as win_sys::DWORD,
            lp_security_descriptor: sd.0,
            b_inherit_handle: 0,
        };
        let handle = unsafe {
            win_sys::CreateFileW(
                tmp_wide.as_ptr(),
                win_sys::GENERIC_WRITE | win_sys::READ_CONTROL,
                win_sys::FILE_SHARE_ALL,
                &mut sa as *mut win_sys::SECURITY_ATTRIBUTES as *mut core::ffi::c_void,
                win_sys::CREATE_NEW,
                win_sys::FILE_ATTRIBUTE_NORMAL | win_sys::FILE_FLAG_OPEN_REPARSE_POINT,
                core::ptr::null_mut(),
            )
        };
        if handle == win_sys::INVALID_HANDLE_VALUE {
            return Err(io::Error::last_os_error());
        }
        let mut f = unsafe { File::from_raw_handle(handle as RawHandle) };
        let raw_h = f.as_raw_handle() as win_sys::HANDLE;
        let tmp_info = match win_file_info_for_handle(raw_h) {
            Ok(i) => i,
            Err(e) => {
                drop(f);
                unsafe {
                    let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
                }
                return Err(e);
            }
        };
        if let Err(e) = win_verify_regular_file_info(&tmp_info, &tmp_name)
            .and_then(|()| win_verify_handle_security(raw_h, &tmp_name))
        {
            drop(f);
            unsafe {
                let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
            }
            return Err(e);
        }
        #[cfg(test)]
        let write_res = if tmp_tag.starts_with("entry_") && bytes.len() >= 2 {
            let split = bytes.len() / 2;
            f.write_all(&bytes[..split]).and_then(|()| f.flush()).and_then(|()| {
                invoke_test_mid_tmp_write_hook(&tmp_name);
                f.write_all(&bytes[split..]).and_then(|()| f.flush())
            })
        } else {
            f.write_all(bytes).and_then(|()| f.flush())
        };
        #[cfg(not(test))]
        let write_res = f.write_all(bytes).and_then(|()| f.flush());

        if let Err(e) = write_res {
            drop(f);
            unsafe {
                let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
            }
            return Err(e);
        }
        drop(f);

        // Final directory-swap check immediately before atomic MoveFileExW commit!
        if let Err(e) = self.verify_still_bound() {
            unsafe {
                let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
            }
            return Err(e);
        }

        // Re-check destination is still not a reparse point / hardlink right before publish.
        match win_stat_private_file(&dest_path, dest_name) {
            Ok(info) => {
                if (info.dw_file_attributes & win_sys::FILE_ATTRIBUTE_READONLY) != 0 {
                    unsafe {
                        let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
                    }
                    return Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        format!("destination cache file '{}' is read-only", dest_name),
                    ));
                }
            }
            Err(e) if e.kind() == io::ErrorKind::NotFound => {}
            Err(e) => {
                unsafe {
                    let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
                }
                return Err(e);
            }
        }

        let mut last_err = None;
        for attempt in 0..8 {
            let ok = unsafe {
                win_sys::MoveFileExW(
                    tmp_wide.as_ptr(),
                    dest_wide.as_ptr(),
                    win_sys::MOVEFILE_REPLACE_EXISTING | win_sys::MOVEFILE_WRITE_THROUGH,
                )
            };
            if ok != 0 {
                return Ok(());
            }
            let code = unsafe { win_sys::GetLastError() };
            let err = io::Error::from_raw_os_error(code as i32);
            if (code == win_sys::ERROR_SHARING_VIOLATION || code == win_sys::ERROR_ACCESS_DENIED)
                && attempt + 1 < 8
            {
                last_err = Some(err);
                std::thread::sleep(Duration::from_millis(3));
                continue;
            }
            last_err = Some(err);
            break;
        }
        unsafe {
            let _ = win_sys::DeleteFileW(tmp_wide.as_ptr());
        }
        Err(last_err.unwrap_or_else(|| io::Error::other("MoveFileExW failed")))
    }

    #[cfg(all(not(unix), not(windows)))]
    pub fn write_private_file_atomic_at(
        &self,
        _subdir: &str,
        _dest_name: &str,
        _bytes: &[u8],
        _tmp_tag: &str,
    ) -> io::Result<()> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "persistent cache atomic write is unsupported on this platform",
        ))
    }

    /// Safely unlink a regular, owner-owned, non-symlink file strictly inside a verified directory FD.
    #[cfg(unix)]
    pub fn safe_remove_file_at(&self, dir: &File, filename: &str) -> io::Result<bool> {
        if !is_safe_filename(filename) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "unsafe filename"));
        }
        match self.stat_file_at(dir, filename) {
            Ok(_) => {}
            Err(e) if e.raw_os_error() == Some(unix_sys::ENOENT) => return Ok(false),
            Err(e) => return Err(e),
        }
        let cname = cstr_from_bytes(filename.as_bytes())?;
        let rc = unsafe { unix_sys::unlinkat(dir.as_raw_fd(), cname.as_ptr() as *const u8, 0) };
        if rc != 0 {
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(unix_sys::ENOENT) {
                return Ok(false);
            }
            return Err(err);
        }
        Ok(true)
    }

    #[cfg(windows)]
    pub fn safe_remove_file_at(&self, subdir: &str, filename: &str) -> io::Result<bool> {
        self.verify_still_bound()?;
        let path = self.resolve_subdir_path(subdir, filename)?;
        match win_stat_private_file(&path, filename) {
            Ok(_) => {}
            Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(false),
            Err(e) => return Err(e),
        }
        let wide = to_wide_null(&path)?;
        let ok = unsafe { win_sys::DeleteFileW(wide.as_ptr()) };
        if ok != 0 {
            return Ok(true);
        }
        let code = unsafe { win_sys::GetLastError() };
        if code == win_sys::ERROR_FILE_NOT_FOUND || code == win_sys::ERROR_PATH_NOT_FOUND {
            return Ok(false);
        }
        Err(io::Error::from_raw_os_error(code as i32))
    }

    #[cfg(all(not(unix), not(windows)))]
    pub fn safe_remove_file_at(&self, _subdir: &str, _filename: &str) -> io::Result<bool> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "persistent cache safe remove is unsupported on this platform",
        ))
    }

    /// Enumerate filenames inside a verified subdirectory (after re-verifying namespace binding).
    pub fn list_subdir_filenames(&self, subdir: &str) -> io::Result<Vec<String>> {
        self.verify_still_bound()?;
        let p = if subdir.is_empty() {
            self.ns_path.clone()
        } else {
            self.ns_path.join(subdir)
        };
        let mut names = Vec::new();
        for ent in fs::read_dir(&p)?.flatten() {
            let s = ent.file_name().to_string_lossy().into_owned();
            if is_safe_filename(&s) {
                names.push(s);
            }
        }
        names.sort();
        Ok(names)
    }
}

/// Check if a Unix PID is definitely dead (`kill(pid, 0) == -1 && errno == ESRCH`).
#[cfg(unix)]
pub fn is_pid_definitely_dead(pid: u32) -> bool {
    if pid == 0 || pid > (i32::MAX as u32) {
        return true;
    }
    let rc = unsafe { unix_sys::kill(pid as i32, 0) };
    if rc == 0 {
        return false;
    }
    io::Error::last_os_error().raw_os_error() == Some(unix_sys::ESRCH)
}

#[cfg(windows)]
pub fn is_pid_definitely_dead(pid: u32) -> bool {
    if pid == 0 {
        return true;
    }
    let handle = unsafe { win_sys::OpenProcess(win_sys::PROCESS_QUERY_LIMITED_INFORMATION, 0, pid) };
    if handle.is_null() {
        let err = unsafe { win_sys::GetLastError() };
        return err == win_sys::ERROR_INVALID_PARAMETER;
    }
    let mut exit_code: win_sys::DWORD = 0;
    let ok = unsafe { win_sys::GetExitCodeProcess(handle, &mut exit_code) };
    unsafe {
        let _ = win_sys::CloseHandle(handle);
    }
    if ok == 0 {
        return false;
    }
    exit_code != win_sys::STILL_ACTIVE
}

#[cfg(all(not(unix), not(windows)))]
pub fn is_pid_definitely_dead(_pid: u32) -> bool {
    false
}

/// Cross-process exclusive lock on a file inside `locks` using POSIX `flock` or Win32 `LockFileEx`.
/// Automatically released on Drop or process crash/termination.
pub struct FileLock {
    #[cfg(any(unix, windows))]
    file: File,
    #[cfg(all(not(unix), not(windows)))]
    _path: PathBuf,
    pub wait_ms: f64,
}

impl FileLock {
    #[cfg(unix)]
    pub fn acquire_at(locks_dir: &File, lock_name: &str, timeout_ms: u64) -> io::Result<Option<Self>> {
        if !is_safe_filename(lock_name) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid lock filename"));
        }
        let t0 = Instant::now();
        let cname = cstr_from_bytes(lock_name.as_bytes())?;
        // On macOS XNU/APFS, concurrent `openat(O_CREAT | O_NOFOLLOW)` racing to create the
        // same brand-new lock file can transiently return ENOENT to one racer; retry boundedly.
        let mut fd = -1;
        for attempt in 0..8 {
            fd = unsafe {
                unix_sys::openat(
                    locks_dir.as_raw_fd(),
                    cname.as_ptr() as *const u8,
                    unix_sys::O_RDWR | unix_sys::O_CREAT | unix_sys::O_NOFOLLOW | unix_sys::O_CLOEXEC,
                    0o600u32,
                )
            };
            if fd >= 0 {
                break;
            }
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(unix_sys::ENOENT) && attempt + 1 < 8 {
                std::thread::sleep(Duration::from_millis(1));
                continue;
            }
            return Err(err);
        }
        let file = unsafe { File::from_raw_fd(fd) };
        let meta = file.metadata()?;
        let euid = unsafe { unix_sys::geteuid() };
        if !meta.is_file() || meta.uid() != euid || meta.nlink() > 1 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "untrusted lock file metadata",
            ));
        }
        if (meta.mode() & 0o077) != 0 {
            let _ = unsafe { unix_sys::fchmod(file.as_raw_fd(), 0o600) };
        }

        let deadline = t0 + Duration::from_millis(timeout_ms);
        loop {
            let rc = unsafe { unix_sys::flock(file.as_raw_fd(), unix_sys::LOCK_EX | unix_sys::LOCK_NB) };
            if rc == 0 {
                return Ok(Some(Self {
                    file,
                    wait_ms: t0.elapsed().as_secs_f64() * 1000.0,
                }));
            }
            let err = io::Error::last_os_error();
            if err.kind() != io::ErrorKind::WouldBlock && err.raw_os_error() != Some(unix_sys::EAGAIN) {
                return Err(err);
            }
            if Instant::now() >= deadline {
                return Ok(None);
            }
            std::thread::sleep(Duration::from_millis(2));
        }
    }

    #[cfg(windows)]
    pub fn acquire_at(ns: &VerifiedNamespace, lock_name: &str, timeout_ms: u64) -> io::Result<Option<Self>> {
        if !is_safe_filename(lock_name) {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid lock filename"));
        }
        ns.verify_still_bound()?;
        let t0 = Instant::now();
        let lock_path = ns.resolve_subdir_path("locks", lock_name)?;
        let wide = to_wide_null(&lock_path)?;

        let sd = win_make_private_sd(false)?;
        let mut sa = win_sys::SECURITY_ATTRIBUTES {
            n_length: core::mem::size_of::<win_sys::SECURITY_ATTRIBUTES>() as win_sys::DWORD,
            lp_security_descriptor: sd.0,
            b_inherit_handle: 0,
        };
        let mut handle = win_sys::INVALID_HANDLE_VALUE;
        for attempt in 0..8 {
            handle = unsafe {
                win_sys::CreateFileW(
                    wide.as_ptr(),
                    win_sys::GENERIC_READ | win_sys::GENERIC_WRITE | win_sys::READ_CONTROL,
                    win_sys::FILE_SHARE_ALL,
                    &mut sa as *mut win_sys::SECURITY_ATTRIBUTES as *mut core::ffi::c_void,
                    win_sys::OPEN_ALWAYS,
                    win_sys::FILE_ATTRIBUTE_NORMAL | win_sys::FILE_FLAG_OPEN_REPARSE_POINT,
                    core::ptr::null_mut(),
                )
            };
            if handle != win_sys::INVALID_HANDLE_VALUE {
                break;
            }
            let code = unsafe { win_sys::GetLastError() };
            if code == win_sys::ERROR_SHARING_VIOLATION && attempt + 1 < 8 {
                std::thread::sleep(Duration::from_millis(2));
                continue;
            }
            return Err(io::Error::from_raw_os_error(code as i32));
        }

        let file = unsafe { File::from_raw_handle(handle as RawHandle) };
        let raw_h = file.as_raw_handle() as win_sys::HANDLE;
        let info = win_file_info_for_handle(raw_h)?;
        win_verify_regular_file_info(&info, lock_name)?;
        win_verify_handle_security(raw_h, lock_name)?;

        let deadline = t0 + Duration::from_millis(timeout_ms);
        loop {
            let mut overlapped = win_sys::OVERLAPPED::default();
            let ok = unsafe {
                win_sys::LockFileEx(
                    file.as_raw_handle() as win_sys::HANDLE,
                    win_sys::LOCKFILE_EXCLUSIVE_LOCK | win_sys::LOCKFILE_FAIL_IMMEDIATELY,
                    0,
                    u32::MAX,
                    u32::MAX,
                    &mut overlapped,
                )
            };
            if ok != 0 {
                return Ok(Some(Self {
                    file,
                    wait_ms: t0.elapsed().as_secs_f64() * 1000.0,
                }));
            }
            let code = unsafe { win_sys::GetLastError() };
            if code != win_sys::ERROR_LOCK_VIOLATION && code != win_sys::ERROR_IO_PENDING {
                return Err(io::Error::from_raw_os_error(code as i32));
            }
            if Instant::now() >= deadline {
                return Ok(None);
            }
            std::thread::sleep(Duration::from_millis(2));
        }
    }

    #[cfg(all(not(unix), not(windows)))]
    pub fn acquire_at(_ns: &VerifiedNamespace, _lock_name: &str, _timeout_ms: u64) -> io::Result<Option<Self>> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "cross-process file locking is unsupported on this platform",
        ))
    }
}

#[cfg(unix)]
impl Drop for FileLock {
    fn drop(&mut self) {
        unsafe {
            let _ = unix_sys::flock(self.file.as_raw_fd(), unix_sys::LOCK_UN);
        }
    }
}

#[cfg(windows)]
impl Drop for FileLock {
    fn drop(&mut self) {
        let mut overlapped = win_sys::OVERLAPPED::default();
        unsafe {
            let _ = win_sys::UnlockFileEx(
                self.file.as_raw_handle() as win_sys::HANDLE,
                0,
                u32::MAX,
                u32::MAX,
                &mut overlapped,
            );
        }
    }
}

pub type KeyLock = FileLock;

#[cfg(unix)]
pub fn acquire_key_lock_at(ns: &VerifiedNamespace, key: &str, timeout_ms: u64) -> io::Result<Option<KeyLock>> {
    if !is_valid_hex_key(key) {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid lock key"));
    }
    FileLock::acquire_at(&ns.locks_dir, &format!("{}.lock", key), timeout_ms)
}

#[cfg(not(unix))]
pub fn acquire_key_lock_at(ns: &VerifiedNamespace, key: &str, timeout_ms: u64) -> io::Result<Option<KeyLock>> {
    if !is_valid_hex_key(key) {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid lock key"));
    }
    FileLock::acquire_at(ns, &format!("{}.lock", key), timeout_ms)
}

#[cfg(unix)]
pub fn acquire_budget_lock_at(ns: &VerifiedNamespace, timeout_ms: u64) -> io::Result<Option<FileLock>> {
    FileLock::acquire_at(&ns.locks_dir, BUDGET_LOCK_NAME, timeout_ms)
}

#[cfg(not(unix))]
pub fn acquire_budget_lock_at(ns: &VerifiedNamespace, timeout_ms: u64) -> io::Result<Option<FileLock>> {
    FileLock::acquire_at(ns, BUDGET_LOCK_NAME, timeout_ms)
}
