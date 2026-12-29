//! Persistent L2 Yosys RTLIL JSON cache engine (`fpga_cache`).
//!
//! Design invariants (M1-R hardened):
//! - Format version (`CACHE_FORMAT_VERSION = 3`) and namespace (`fpga_analyzer_yosys_l2_v3`)
//!   strictly isolate M1-R corrected dependency semantics from legacy M1 (`v1`) artifacts without
//!   reading, mutating, or deleting legacy files, while keeping global Rust ABI (`v3`) and
//!   product version (`3.2.0`) unchanged.
//! - Full ancestor symlink guards & FD-anchored POSIX operations (`openat`/`mkdirat`/`renameat`/
//!   `unlinkat`/`fchmod`), born-0700 directories, born-0600 sensitive files, and `(dev, ino)`
//!   re-verification to defeat check-then-replace TOCTOU.
//! - Authoritative dependency verification: every positive dependency is re-hashed (SHA-256) and
//!   checked for canonical identity & symlink target; every negative probe must still be absent.
//! - Two-level deadlock-free locking: per-key `flock` (`locks/<key>.lock`) for synthesis dedup +
//!   short namespace-wide budget/commit `flock` (`locks/_budget.lock`) for atomic cross-key total
//!   budget accounting, active-safe LRU eviction, and dead orphan/temp reclamation.

pub mod fs_sec;
pub mod sha256;

use fs_sec::{
    acquire_budget_lock_at, acquire_key_lock_at, is_pid_definitely_dead, is_valid_hex_key,
    KeyLock, VerifiedNamespace, NAMESPACE_MARKER_NAME,
};
use serde::{Deserialize, Serialize};
use sha256::{sha256_file_hex, sha256_hex, sha256_reader_hex};
use std::collections::{HashMap, HashSet};
use std::fs::{self, OpenOptions};
use std::path::{Path, PathBuf};
use std::time::{Instant, SystemTime, UNIX_EPOCH};

#[cfg(unix)]
use std::os::unix::fs::MetadataExt;

pub const CACHE_ABI_VERSION: u32 = 1;
pub const CACHE_FORMAT_VERSION: u32 = 3;
pub const DEFAULT_MAX_TOTAL_BYTES: u64 = 2u64 * 1024 * 1024 * 1024; // 2 GiB
pub const DEFAULT_MAX_ENTRY_BYTES: u64 = 256u64 * 1024 * 1024; // 256 MiB
pub const DEFAULT_LOCK_TIMEOUT_MS: u64 = 30_000;
pub const MAX_MANIFEST_BYTES: u64 = 16 * 1024 * 1024; // 16 MiB cap before allocation
pub const MAX_TOOL_RECORD_BYTES: u64 = 256 * 1024; // 256 KiB cap before allocation

#[derive(Debug, Clone)]
pub struct CacheConfig {
    pub cache_dir: PathBuf,
    pub max_total_bytes: u64,
    pub max_entry_bytes: u64,
    pub lock_timeout_ms: u64,
}

impl CacheConfig {
    pub fn new(cache_dir: impl Into<PathBuf>) -> Self {
        Self {
            cache_dir: cache_dir.into(),
            max_total_bytes: DEFAULT_MAX_TOTAL_BYTES,
            max_entry_bytes: DEFAULT_MAX_ENTRY_BYTES,
            lock_timeout_ms: DEFAULT_LOCK_TIMEOUT_MS,
        }
    }
}

fn now_unix_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ToolCapabilityRecord {
    pub format_version: u32,
    pub tool_key_sha256: String,
    pub exe_canonical_path: String,
    pub exe_sha256: String,
    pub exe_size: u64,
    pub env_fingerprint: String,
    pub version_output: String,
    pub has_tcl: bool,
    pub has_dep_e: bool,
    pub created_unix_ms: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct DepEntry {
    pub raw_path: String,
    pub resolved_path: String,
    pub is_symlink: bool,
    pub symlink_target: String,
    pub size: u64,
    pub mtime_ns: i64,
    pub dev: u64,
    pub ino: u64,
    pub sha256: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct NegProbe {
    pub candidate_path: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct EntryManifest {
    pub format_version: u32,
    pub synth_key_sha256: String,
    pub tool_key_sha256: String,
    pub payload_bytes: u64,
    pub payload_sha256: String,
    pub modules_elaborated: u64,
    pub blackbox_modules: u64,
    pub has_synthesizable_module: bool,
    pub dependencies: Vec<DepEntry>,
    pub negative_probes: Vec<NegProbe>,
    pub created_unix_ms: u64,
    pub last_accessed_unix_ms: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct HintRecord {
    pub format_version: u32,
    pub synth_key_sha256: String,
    pub tool_key_sha256: String,
    pub discovered_paths: Vec<String>,
    pub created_unix_ms: u64,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct CacheUsageStats {
    pub valid_entries_count: u64,
    pub valid_entries_bytes: u64,
    pub inflight_reserved_bytes: u64,
    pub temp_bytes: u64,
    pub orphan_bytes: u64,
    pub metadata_bytes: u64,
    pub total_managed_bytes: u64,
    pub reclaimed_orphan_count: u64,
    pub reclaimed_orphan_bytes: u64,
    pub reclaimed_temp_count: u64,
    pub reclaimed_temp_bytes: u64,
    pub budget_lock_wait_ms: f64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LookupStatus {
    Hit,
    Miss,
    StaleDepChanged,
    StaleDepMissing,
    StaleSymlinkChanged,
    StaleNegativeProbeHit,
    Corrupt,
    BudgetRejected,
    CacheUnavailable,
}

impl LookupStatus {
    pub fn as_str(&self) -> &'static str {
        match self {
            LookupStatus::Hit => "hit",
            LookupStatus::Miss => "miss",
            LookupStatus::StaleDepChanged => "stale_dep_changed",
            LookupStatus::StaleDepMissing => "stale_dep_missing",
            LookupStatus::StaleSymlinkChanged => "stale_symlink_changed",
            LookupStatus::StaleNegativeProbeHit => "stale_negative_probe_hit",
            LookupStatus::Corrupt => "corrupt",
            LookupStatus::BudgetRejected => "budget_rejected",
            LookupStatus::CacheUnavailable => "cache_unavailable",
        }
    }
}

#[derive(Debug, Clone)]
pub struct LookupOutcome {
    pub status: LookupStatus,
    pub reason: String,
    pub payload: Vec<u8>,
    pub payload_sha256: String,
    pub dep_count: usize,
    pub neg_probe_count: usize,
    pub modules_elaborated: u64,
    pub blackbox_modules: u64,
    pub lookup_ms: f64,
    pub dep_verify_ms: f64,
    pub hash_ms: f64,
    pub read_ms: f64,
}

impl LookupOutcome {
    fn empty(status: LookupStatus, reason: impl Into<String>) -> Self {
        Self {
            status,
            reason: reason.into(),
            payload: Vec::new(),
            payload_sha256: String::new(),
            dep_count: 0,
            neg_probe_count: 0,
            modules_elaborated: 0,
            blackbox_modules: 0,
            lookup_ms: 0.0,
            dep_verify_ms: 0.0,
            hash_ms: 0.0,
            read_ms: 0.0,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CommitStatus {
    Committed,
    SkippedTooLarge,
    SkippedBudgetInsufficient,
    IoError,
    InvalidInput,
}

impl CommitStatus {
    pub fn as_str(&self) -> &'static str {
        match self {
            CommitStatus::Committed => "committed",
            CommitStatus::SkippedTooLarge => "skipped_too_large",
            CommitStatus::SkippedBudgetInsufficient => "skipped_budget_insufficient",
            CommitStatus::IoError => "io_error",
            CommitStatus::InvalidInput => "invalid_input",
        }
    }
}

#[derive(Debug, Clone)]
pub struct CommitOutcome {
    pub status: CommitStatus,
    pub reason: String,
    pub written_bytes: u64,
    pub total_cache_bytes: u64,
    pub evicted_entries: u64,
    pub write_ms: f64,
    pub hash_ms: f64,
    pub budget_lock_wait_ms: f64,
    pub usage: CacheUsageStats,
}

/// Inspect a filesystem dependency and compute its authoritative SHA-256 + identity snapshot.
pub fn snapshot_dependency(raw_path: &str, path_to_open: &Path) -> Result<DepEntry, String> {
    let lmeta = fs::symlink_metadata(path_to_open)
        .map_err(|e| format!("lstat failed for '{}': {}", raw_path, e))?;
    let is_symlink = lmeta.file_type().is_symlink();
    let symlink_target = if is_symlink {
        fs::read_link(path_to_open)
            .map(|p| p.to_string_lossy().into_owned())
            .map_err(|e| format!("readlink failed for '{}': {}", raw_path, e))?
    } else {
        String::new()
    };

    let resolved = fs::canonicalize(path_to_open)
        .map_err(|e| format!("canonicalize failed for '{}': {}", raw_path, e))?;
    let mut f = OpenOptions::new()
        .read(true)
        .open(&resolved)
        .map_err(|e| format!("open failed for '{}': {}", raw_path, e))?;
    let meta = f
        .metadata()
        .map_err(|e| format!("fstat failed for '{}': {}", raw_path, e))?;
    if !meta.is_file() {
        return Err(format!("dependency is not a regular file: '{}'", raw_path));
    }
    let (digest, read_size) = sha256_reader_hex(&mut f)
        .map_err(|e| format!("hash read failed for '{}': {}", raw_path, e))?;
    let post_meta = f
        .metadata()
        .map_err(|e| format!("post-fstat failed for '{}': {}", raw_path, e))?;
    if post_meta.len() != meta.len() || read_size != meta.len() {
        return Err(format!("dependency size changed while hashing: '{}'", raw_path));
    }

    #[cfg(unix)]
    let (mtime_ns, dev, ino) = (
        meta.mtime().saturating_mul(1_000_000_000).saturating_add(meta.mtime_nsec()),
        meta.dev(),
        meta.ino(),
    );
    #[cfg(windows)]
    let (mtime_ns, dev, ino) = {
        let (d, i) = fs_sec::file_dev_ino(&f);
        (
            meta.modified()
                .ok()
                .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                .map(|dur| dur.as_nanos() as i64)
                .unwrap_or(0),
            d,
            i,
        )
    };
    #[cfg(all(not(unix), not(windows)))]
    let (mtime_ns, dev, ino) = (
        meta.modified()
            .ok()
            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
            .map(|d| d.as_nanos() as i64)
            .unwrap_or(0),
        0u64,
        0u64,
    );

    Ok(DepEntry {
        raw_path: raw_path.to_string(),
        resolved_path: resolved.to_string_lossy().into_owned(),
        is_symlink,
        symlink_target,
        size: meta.len(),
        mtime_ns,
        dev,
        ino,
        sha256: digest,
    })
}

/// Look up cached tool capability record (keyed by tool_key_sha256, verified against exe_sha256 + canonical path + env).
pub fn tool_lookup(
    cfg: &CacheConfig,
    tool_key_sha256: &str,
    exe_sha256: &str,
    exe_canonical_path: &str,
    env_fingerprint: &str,
) -> Result<Option<ToolCapabilityRecord>, String> {
    if !is_valid_hex_key(tool_key_sha256) || !is_valid_hex_key(exe_sha256) {
        return Err("invalid hex key for tool lookup".to_string());
    }
    let ns = VerifiedNamespace::open_or_create(&cfg.cache_dir).map_err(|e| e.to_string())?;
    let fname = format!("{}.json", tool_key_sha256);
    #[cfg(unix)]
    let bytes = match ns.read_private_file_bounded_at(&ns.tools_dir, &fname, MAX_TOOL_RECORD_BYTES) {
        Ok(b) => b,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(_) => return Ok(None),
    };
    #[cfg(not(unix))]
    let bytes = match ns.read_private_file_bounded_at("tools", &fname, MAX_TOOL_RECORD_BYTES) {
        Ok(b) => b,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(_) => return Ok(None),
    };
    let rec: ToolCapabilityRecord = match serde_json::from_slice(&bytes) {
        Ok(r) => r,
        Err(_) => return Ok(None),
    };
    if rec.format_version != CACHE_FORMAT_VERSION
        || rec.tool_key_sha256 != tool_key_sha256
        || rec.exe_sha256 != exe_sha256
        || rec.exe_canonical_path != exe_canonical_path
        || rec.env_fingerprint != env_fingerprint
    {
        return Ok(None);
    }
    Ok(Some(rec))
}

pub fn tool_store(cfg: &CacheConfig, mut rec: ToolCapabilityRecord) -> Result<(), String> {
    if !is_valid_hex_key(&rec.tool_key_sha256) || !is_valid_hex_key(&rec.exe_sha256) {
        return Err("invalid hex key for tool store".to_string());
    }
    let ns = VerifiedNamespace::open_or_create(&cfg.cache_dir).map_err(|e| e.to_string())?;
    rec.format_version = CACHE_FORMAT_VERSION;
    if rec.created_unix_ms == 0 {
        rec.created_unix_ms = now_unix_ms();
    }
    let encoded = serde_json::to_vec(&rec).map_err(|e| e.to_string())?;
    let fname = format!("{}.json", rec.tool_key_sha256);
    #[cfg(unix)]
    {
        ns.write_private_file_atomic_at(&ns.tools_dir, &fname, &encoded, "tool")
            .map_err(|e| e.to_string())
    }
    #[cfg(not(unix))]
    {
        ns.write_private_file_atomic_at("tools", &fname, &encoded, "tool")
            .map_err(|e| e.to_string())
    }
}

pub fn hint_lookup(
    cfg: &CacheConfig,
    synth_key_sha256: &str,
    tool_key_sha256: &str,
) -> Result<Option<HintRecord>, String> {
    if !is_valid_hex_key(synth_key_sha256) || !is_valid_hex_key(tool_key_sha256) {
        return Err("invalid hex key for hint lookup".to_string());
    }
    let ns = VerifiedNamespace::open_or_create(&cfg.cache_dir).map_err(|e| e.to_string())?;
    let fname = format!("{}.hint.json", synth_key_sha256);
    #[cfg(unix)]
    let bytes = match ns.read_private_file_bounded_at(&ns.hints_dir, &fname, MAX_MANIFEST_BYTES) {
        Ok(b) => b,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(_) => return Ok(None),
    };
    #[cfg(not(unix))]
    let bytes = match ns.read_private_file_bounded_at("hints", &fname, MAX_MANIFEST_BYTES) {
        Ok(b) => b,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(_) => return Ok(None),
    };
    let rec: HintRecord = match serde_json::from_slice(&bytes) {
        Ok(r) => r,
        Err(_) => return Ok(None),
    };
    if rec.format_version != CACHE_FORMAT_VERSION
        || rec.synth_key_sha256 != synth_key_sha256
        || rec.tool_key_sha256 != tool_key_sha256
    {
        return Ok(None);
    }
    Ok(Some(rec))
}

pub fn hint_store(cfg: &CacheConfig, mut rec: HintRecord) -> Result<(), String> {
    if !is_valid_hex_key(&rec.synth_key_sha256) || !is_valid_hex_key(&rec.tool_key_sha256) {
        return Err("invalid hex key for hint store".to_string());
    }
    let ns = VerifiedNamespace::open_or_create(&cfg.cache_dir).map_err(|e| e.to_string())?;
    rec.format_version = CACHE_FORMAT_VERSION;
    if rec.created_unix_ms == 0 {
        rec.created_unix_ms = now_unix_ms();
    }
    let encoded = serde_json::to_vec(&rec).map_err(|e| e.to_string())?;
    let fname = format!("{}.hint.json", rec.synth_key_sha256);
    #[cfg(unix)]
    {
        ns.write_private_file_atomic_at(&ns.hints_dir, &fname, &encoded, "hint")
            .map_err(|e| e.to_string())
    }
    #[cfg(not(unix))]
    {
        ns.write_private_file_atomic_at("hints", &fname, &encoded, "hint")
            .map_err(|e| e.to_string())
    }
}

pub fn acquire_key_lock(cfg: &CacheConfig, synth_key_sha256: &str) -> Result<Option<KeyLock>, String> {
    if !is_valid_hex_key(synth_key_sha256) {
        return Err("invalid synth key".to_string());
    }
    let ns = VerifiedNamespace::open_or_create(&cfg.cache_dir).map_err(|e| e.to_string())?;
    acquire_key_lock_at(&ns, synth_key_sha256, cfg.lock_timeout_ms).map_err(|e| e.to_string())
}

struct StoredEntryInfo {
    key: String,
    last_accessed_unix_ms: u64,
    created_unix_ms: u64,
    total_bytes: u64,
}

fn parse_tmp_entry_key_and_pid(name: &str) -> (Option<&str>, Option<u32>) {
    // Format: tmp_<tag>_<pid>_<nonce>.part
    // Entry writes use tag = "entry_<64hex>" -> "tmp_entry_<64hex>_<pid>_<nonce>.part"
    let Some(stem) = name.strip_prefix("tmp_").and_then(|s| s.strip_suffix(".part")) else {
        return (None, None);
    };
    let parts: Vec<&str> = stem.rsplitn(3, '_').collect();
    // rsplitn(3, '_') gives [nonce, pid, tag]
    let pid = if parts.len() >= 2 {
        parts[1].parse::<u32>().ok()
    } else {
        None
    };
    let key = if let Some(rest) = stem.strip_prefix("entry_") {
        rest.split('_').next().filter(|k| is_valid_hex_key(k))
    } else {
        None
    };
    (key, pid)
}

#[cfg(unix)]
fn file_size_at(ns: &VerifiedNamespace, dir: &fs::File, name: &str) -> u64 {
    ns.stat_file_at(dir, name).map(|m| m.len()).unwrap_or(0)
}

#[cfg(windows)]
fn file_size_at(ns: &VerifiedNamespace, subdir: &str, name: &str) -> u64 {
    ns.stat_file_at(subdir, name).unwrap_or(0)
}

#[cfg(all(not(unix), not(windows)))]
fn file_size_at(ns: &VerifiedNamespace, subdir: &str, name: &str) -> u64 {
    let p = if subdir.is_empty() {
        ns.ns_path.join(name)
    } else {
        ns.ns_path.join(subdir).join(name)
    };
    fs::symlink_metadata(&p).map(|m| m.len()).unwrap_or(0)
}

/// Measure ALL product-managed files inside the verified namespace and optionally reclaim
/// dead orphan payloads, dangling manifests, and dead crash temp files.
/// Caller MUST hold `BudgetLock` (`_budget.lock`).
fn reclaim_and_measure_locked(
    ns: &VerifiedNamespace,
    reclaim_dead: bool,
    active_key_held_by_caller: Option<&str>,
) -> (CacheUsageStats, Vec<StoredEntryInfo>) {
    let mut stats = CacheUsageStats::default();
    let mut valid_items = Vec::new();

    // 1. Scan `entries/`
    let entry_names = ns.list_subdir_filenames("entries").unwrap_or_default();
    let mut manifests: HashMap<String, String> = HashMap::new();
    let mut payloads: HashMap<String, String> = HashMap::new();
    let mut stray_entries: Vec<String> = Vec::new();

    for name in entry_names {
        if let Some(key) = name.strip_suffix(".manifest.json") {
            if is_valid_hex_key(key) {
                manifests.insert(key.to_string(), name);
                continue;
            }
        } else if let Some(key) = name.strip_suffix(".payload.json") {
            if is_valid_hex_key(key) {
                payloads.insert(key.to_string(), name);
                continue;
            }
        }
        stray_entries.push(name);
    }

    // Complete entries (both manifest & payload exist)
    let mut matched_keys: HashSet<String> = HashSet::new();
    for (key, mname) in &manifests {
        if let Some(pname) = payloads.get(key) {
            matched_keys.insert(key.clone());
            #[cfg(unix)]
            let (m_sz, p_sz) = (
                file_size_at(ns, &ns.entries_dir, mname),
                file_size_at(ns, &ns.entries_dir, pname),
            );
            #[cfg(not(unix))]
            let (m_sz, p_sz) = (
                file_size_at(ns, "entries", mname),
                file_size_at(ns, "entries", pname),
            );
            let mut last_acc = 0u64;
            let mut created = 0u64;
            #[cfg(unix)]
            let mb_res = ns.read_private_file_bounded_at(&ns.entries_dir, mname, MAX_MANIFEST_BYTES);
            #[cfg(not(unix))]
            let mb_res = ns.read_private_file_bounded_at("entries", mname, MAX_MANIFEST_BYTES);
            if let Ok(mb) = mb_res {
                if let Ok(m) = serde_json::from_slice::<EntryManifest>(&mb) {
                    last_acc = m.last_accessed_unix_ms;
                    created = m.created_unix_ms;
                }
            }
            let sz = m_sz.saturating_add(p_sz);
            stats.valid_entries_count += 1;
            stats.valid_entries_bytes = stats.valid_entries_bytes.saturating_add(sz);
            valid_items.push(StoredEntryInfo {
                key: key.clone(),
                last_accessed_unix_ms: last_acc,
                created_unix_ms: created,
                total_bytes: sz,
            });
        } else {
            // Dangling manifest without payload -> orphan
            #[cfg(unix)]
            let m_sz = file_size_at(ns, &ns.entries_dir, mname);
            #[cfg(not(unix))]
            let m_sz = file_size_at(ns, "entries", mname);

            let is_caller_key = active_key_held_by_caller == Some(key.as_str());
            let mut reclaimed = false;
            if reclaim_dead && !is_caller_key {
                if let Ok(Some(_guard)) = acquire_key_lock_at(ns, key, 0) {
                    #[cfg(unix)]
                    let rm = ns.safe_remove_file_at(&ns.entries_dir, mname);
                    #[cfg(not(unix))]
                    let rm = ns.safe_remove_file_at("entries", mname);
                    if matches!(rm, Ok(true)) {
                        stats.reclaimed_orphan_count += 1;
                        stats.reclaimed_orphan_bytes = stats.reclaimed_orphan_bytes.saturating_add(m_sz);
                        reclaimed = true;
                    }
                }
            }
            if !reclaimed {
                if is_caller_key || matches!(acquire_key_lock_at(ns, key, 0), Ok(None)) {
                    stats.inflight_reserved_bytes = stats.inflight_reserved_bytes.saturating_add(m_sz);
                } else {
                    stats.orphan_bytes = stats.orphan_bytes.saturating_add(m_sz);
                }
            }
        }
    }

    // Orphan payloads (payload exists without matching manifest — e.g. crash between payload & manifest rename!)
    for (key, pname) in &payloads {
        if matched_keys.contains(key) {
            continue;
        }
        #[cfg(unix)]
        let p_sz = file_size_at(ns, &ns.entries_dir, pname);
        #[cfg(not(unix))]
        let p_sz = file_size_at(ns, "entries", pname);

        let is_caller_key = active_key_held_by_caller == Some(key.as_str());
        if is_caller_key {
            // Caller owns this key lock and is about to overwrite/clean it
            if reclaim_dead {
                #[cfg(unix)]
                let rm = ns.safe_remove_file_at(&ns.entries_dir, pname);
                #[cfg(not(unix))]
                let rm = ns.safe_remove_file_at("entries", pname);
                if matches!(rm, Ok(true)) {
                    stats.reclaimed_orphan_count += 1;
                    stats.reclaimed_orphan_bytes = stats.reclaimed_orphan_bytes.saturating_add(p_sz);
                    continue;
                }
            }
            stats.inflight_reserved_bytes = stats.inflight_reserved_bytes.saturating_add(p_sz);
            continue;
        }

        // Probe non-blocking key lock: if free -> dead writer orphan; if locked -> active in-flight writer!
        match acquire_key_lock_at(ns, key, 0) {
            Ok(Some(_guard)) => {
                if reclaim_dead {
                    #[cfg(unix)]
                    let rm = ns.safe_remove_file_at(&ns.entries_dir, pname);
                    #[cfg(not(unix))]
                    let rm = ns.safe_remove_file_at("entries", pname);
                    if matches!(rm, Ok(true)) {
                        stats.reclaimed_orphan_count += 1;
                        stats.reclaimed_orphan_bytes = stats.reclaimed_orphan_bytes.saturating_add(p_sz);
                        continue;
                    }
                }
                stats.orphan_bytes = stats.orphan_bytes.saturating_add(p_sz);
            }
            _ => {
                stats.inflight_reserved_bytes = stats.inflight_reserved_bytes.saturating_add(p_sz);
            }
        }
    }

    for stray in stray_entries {
        #[cfg(unix)]
        let sz = file_size_at(ns, &ns.entries_dir, &stray);
        #[cfg(not(unix))]
        let sz = file_size_at(ns, "entries", &stray);
        stats.orphan_bytes = stats.orphan_bytes.saturating_add(sz);
    }

    // 2. Scan `tmp/` (reclaim dead temps from crashed writers; count live temps!)
    let tmp_names = ns.list_subdir_filenames("tmp").unwrap_or_default();
    let self_pid = std::process::id();
    for tname in tmp_names {
        #[cfg(unix)]
        let sz = file_size_at(ns, &ns.tmp_dir, &tname);
        #[cfg(not(unix))]
        let sz = file_size_at(ns, "tmp", &tname);

        let (opt_key, opt_pid) = parse_tmp_entry_key_and_pid(&tname);
        let is_dead = if let Some(k) = opt_key {
            if active_key_held_by_caller == Some(k) {
                true
            } else {
                matches!(acquire_key_lock_at(ns, k, 0), Ok(Some(_)))
            }
        } else if let Some(pid) = opt_pid {
            pid != self_pid && is_pid_definitely_dead(pid)
        } else {
            false
        };

        if reclaim_dead && is_dead {
            #[cfg(unix)]
            let rm = ns.safe_remove_file_at(&ns.tmp_dir, &tname);
            #[cfg(not(unix))]
            let rm = ns.safe_remove_file_at("tmp", &tname);
            if matches!(rm, Ok(true)) {
                stats.reclaimed_temp_count += 1;
                stats.reclaimed_temp_bytes = stats.reclaimed_temp_bytes.saturating_add(sz);
                continue;
            }
        }
        stats.temp_bytes = stats.temp_bytes.saturating_add(sz);
    }

    // 3. Scan metadata (`tools/`, `hints/`, `locks/`, namespace marker)
    for (sub, is_root) in [("tools", false), ("hints", false), ("locks", false)] {
        let _ = is_root;
        for fname in ns.list_subdir_filenames(sub).unwrap_or_default() {
            #[cfg(unix)]
            let sz = match sub {
                "tools" => file_size_at(ns, &ns.tools_dir, &fname),
                "hints" => file_size_at(ns, &ns.hints_dir, &fname),
                "locks" => file_size_at(ns, &ns.locks_dir, &fname),
                _ => 0,
            };
            #[cfg(not(unix))]
            let sz = file_size_at(ns, sub, &fname);
            stats.metadata_bytes = stats.metadata_bytes.saturating_add(sz);
        }
    }
    #[cfg(unix)]
    {
        if let Ok(m) = ns.stat_file_at(&ns.ns_dir, NAMESPACE_MARKER_NAME) {
            stats.metadata_bytes = stats.metadata_bytes.saturating_add(m.len());
        }
    }
    #[cfg(not(unix))]
    {
        stats.metadata_bytes = stats
            .metadata_bytes
            .saturating_add(file_size_at(ns, "", NAMESPACE_MARKER_NAME));
    }

    stats.total_managed_bytes = stats
        .valid_entries_bytes
        .saturating_add(stats.inflight_reserved_bytes)
        .saturating_add(stats.temp_bytes)
        .saturating_add(stats.orphan_bytes)
        .saturating_add(stats.metadata_bytes);

    (stats, valid_items)
}

/// Inspect exact categorized namespace disk usage (and optionally reclaim dead orphans/temps).
pub fn inspect_usage(cfg: &CacheConfig, reclaim_dead: bool) -> Result<CacheUsageStats, String> {
    let ns = VerifiedNamespace::open_or_create(&cfg.cache_dir).map_err(|e| e.to_string())?;
    let budget_lock = acquire_budget_lock_at(&ns, cfg.lock_timeout_ms)
        .map_err(|e| e.to_string())?
        .ok_or_else(|| "budget_lock_timeout".to_string())?;
    let wait_ms = budget_lock.wait_ms;
    let (mut stats, _) = reclaim_and_measure_locked(&ns, reclaim_dead, None);
    stats.budget_lock_wait_ms = wait_ms;
    Ok(stats)
}

/// Authoritative L2 entry lookup:
/// 1. Opens verified FD-pinned namespace & checks format_version == 2, key, tool, size bounds BEFORE allocation.
/// 2. Re-checks EVERY negative probe (`lstat` must return `NotFound`).
/// 3. Re-checks EVERY positive dependency (canonical path, symlink target, regular file, content SHA-256).
/// 4. Reads payload via pinned FD & verifies length + SHA-256 digest.
pub fn entry_lookup(
    cfg: &CacheConfig,
    synth_key_sha256: &str,
    expected_tool_key_sha256: &str,
) -> LookupOutcome {
    let t_start = Instant::now();
    if !is_valid_hex_key(synth_key_sha256) || !is_valid_hex_key(expected_tool_key_sha256) {
        return LookupOutcome::empty(LookupStatus::CacheUnavailable, "invalid_hex_key");
    }
    let ns = match VerifiedNamespace::open_or_create(&cfg.cache_dir) {
        Ok(p) => p,
        Err(e) => {
            let mut o = LookupOutcome::empty(LookupStatus::CacheUnavailable, format!("namespace_error: {}", e));
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
    };

    let manifest_name = format!("{}.manifest.json", synth_key_sha256);
    let payload_name = format!("{}.payload.json", synth_key_sha256);

    #[cfg(unix)]
    let manifest_read = ns.read_private_file_bounded_at(&ns.entries_dir, &manifest_name, MAX_MANIFEST_BYTES);
    #[cfg(not(unix))]
    let manifest_read = ns.read_private_file_bounded_at("entries", &manifest_name, MAX_MANIFEST_BYTES);

    let manifest_bytes = match manifest_read {
        Ok(b) => b,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            // If a dead orphan payload exists for this key (writer crashed after payload before manifest),
            // attempt non-blocking orphan sweep while strictly returning Miss (NEVER a hit!).
            #[cfg(unix)]
            let has_orphan_payload = ns.stat_file_at(&ns.entries_dir, &payload_name).is_ok();
            #[cfg(windows)]
            let has_orphan_payload = ns.stat_file_at("entries", &payload_name).is_ok();
            #[cfg(all(not(unix), not(windows)))]
            let has_orphan_payload = ns.ns_path.join("entries").join(&payload_name).exists();
            if has_orphan_payload {
                if let Ok(Some(_bg)) = acquire_budget_lock_at(&ns, 0) {
                    let _ = reclaim_and_measure_locked(&ns, true, None);
                }
            }
            let mut o = LookupOutcome::empty(LookupStatus::Miss, "manifest_not_found");
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
        Err(e) => {
            let mut o = LookupOutcome::empty(LookupStatus::Corrupt, format!("manifest_read_failed: {}", e));
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
    };

    let manifest: EntryManifest = match serde_json::from_slice(&manifest_bytes) {
        Ok(m) => m,
        Err(e) => {
            let mut o = LookupOutcome::empty(LookupStatus::Corrupt, format!("manifest_json_corrupt: {}", e));
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
    };

    if manifest.format_version != CACHE_FORMAT_VERSION {
        let mut o = LookupOutcome::empty(
            LookupStatus::Corrupt,
            format!("unsupported_format_version: {}", manifest.format_version),
        );
        o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
        return o;
    }
    if manifest.synth_key_sha256 != synth_key_sha256 || manifest.tool_key_sha256 != expected_tool_key_sha256 {
        let mut o = LookupOutcome::empty(LookupStatus::Corrupt, "manifest_key_or_tool_mismatch");
        o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
        return o;
    }
    if !is_valid_hex_key(&manifest.payload_sha256) || manifest.payload_bytes == 0 {
        let mut o = LookupOutcome::empty(LookupStatus::Corrupt, "manifest_invalid_payload_meta");
        o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
        return o;
    }
    if manifest.payload_bytes > cfg.max_entry_bytes {
        let mut o = LookupOutcome::empty(
            LookupStatus::BudgetRejected,
            format!("manifest_payload_exceeds_max_entry: {} > {}", manifest.payload_bytes, cfg.max_entry_bytes),
        );
        o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
        return o;
    }

    // Step 2: Verify negative probes & positive dependencies with full content hashing.
    let t_dep = Instant::now();
    let mut hash_ms = 0.0f64;

    for probe in &manifest.negative_probes {
        let p = Path::new(&probe.candidate_path);
        match fs::symlink_metadata(p) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Ok(_) => {
                let mut o = LookupOutcome::empty(
                    LookupStatus::StaleNegativeProbeHit,
                    format!("negative_probe_now_exists: {}", probe.candidate_path),
                );
                o.dep_count = manifest.dependencies.len();
                o.neg_probe_count = manifest.negative_probes.len();
                o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
                o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
                return o;
            }
            Err(e) => {
                let mut o = LookupOutcome::empty(
                    LookupStatus::StaleNegativeProbeHit,
                    format!("negative_probe_unverifiable: {} ({})", probe.candidate_path, e),
                );
                o.dep_count = manifest.dependencies.len();
                o.neg_probe_count = manifest.negative_probes.len();
                o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
                o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
                return o;
            }
        }
    }

    for dep in &manifest.dependencies {
        let raw_p = Path::new(&dep.raw_path);
        let lmeta = match fs::symlink_metadata(raw_p) {
            Ok(m) => m,
            Err(e) => {
                let mut o = LookupOutcome::empty(
                    LookupStatus::StaleDepMissing,
                    format!("dep_missing_or_unreadable: {} ({})", dep.raw_path, e),
                );
                o.dep_count = manifest.dependencies.len();
                o.neg_probe_count = manifest.negative_probes.len();
                o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
                o.hash_ms = hash_ms;
                o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
                return o;
            }
        };
        let cur_is_sym = lmeta.file_type().is_symlink();
        if cur_is_sym != dep.is_symlink {
            let mut o = LookupOutcome::empty(
                LookupStatus::StaleSymlinkChanged,
                format!("dep_symlink_type_changed: {}", dep.raw_path),
            );
            o.dep_count = manifest.dependencies.len();
            o.neg_probe_count = manifest.negative_probes.len();
            o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
            o.hash_ms = hash_ms;
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
        if cur_is_sym {
            let cur_target = fs::read_link(raw_p)
                .map(|t| t.to_string_lossy().into_owned())
                .unwrap_or_default();
            if cur_target != dep.symlink_target {
                let mut o = LookupOutcome::empty(
                    LookupStatus::StaleSymlinkChanged,
                    format!("dep_symlink_target_changed: {}", dep.raw_path),
                );
                o.dep_count = manifest.dependencies.len();
                o.neg_probe_count = manifest.negative_probes.len();
                o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
                o.hash_ms = hash_ms;
                o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
                return o;
            }
        }
        let cur_resolved = match fs::canonicalize(raw_p) {
            Ok(c) => c.to_string_lossy().into_owned(),
            Err(e) => {
                let mut o = LookupOutcome::empty(
                    LookupStatus::StaleDepMissing,
                    format!("dep_canonicalize_failed: {} ({})", dep.raw_path, e),
                );
                o.dep_count = manifest.dependencies.len();
                o.neg_probe_count = manifest.negative_probes.len();
                o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
                o.hash_ms = hash_ms;
                o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
                return o;
            }
        };
        if cur_resolved != dep.resolved_path {
            let mut o = LookupOutcome::empty(
                LookupStatus::StaleSymlinkChanged,
                format!("dep_resolved_path_changed: {}", dep.raw_path),
            );
            o.dep_count = manifest.dependencies.len();
            o.neg_probe_count = manifest.negative_probes.len();
            o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
            o.hash_ms = hash_ms;
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
        let t_h = Instant::now();
        let (cur_sha, cur_size) = match sha256_file_hex(Path::new(&cur_resolved)) {
            Ok(v) => v,
            Err(e) => {
                let mut o = LookupOutcome::empty(
                    LookupStatus::StaleDepMissing,
                    format!("dep_hash_failed: {} ({})", dep.raw_path, e),
                );
                o.dep_count = manifest.dependencies.len();
                o.neg_probe_count = manifest.negative_probes.len();
                o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
                o.hash_ms = hash_ms;
                o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
                return o;
            }
        };
        hash_ms += t_h.elapsed().as_secs_f64() * 1000.0;
        if cur_size != dep.size || cur_sha != dep.sha256 {
            let mut o = LookupOutcome::empty(
                LookupStatus::StaleDepChanged,
                format!("dep_content_hash_changed: {}", dep.raw_path),
            );
            o.dep_count = manifest.dependencies.len();
            o.neg_probe_count = manifest.negative_probes.len();
            o.dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;
            o.hash_ms = hash_ms;
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
    }
    let dep_verify_ms = t_dep.elapsed().as_secs_f64() * 1000.0;

    // Step 3: Read bounded payload via pinned FD & verify length + SHA-256 digest!
    let t_read = Instant::now();
    #[cfg(unix)]
    let payload_res = ns.read_private_file_bounded_at(&ns.entries_dir, &payload_name, cfg.max_entry_bytes);
    #[cfg(not(unix))]
    let payload_res = ns.read_private_file_bounded_at("entries", &payload_name, cfg.max_entry_bytes);

    let payload = match payload_res {
        Ok(b) => b,
        Err(e) => {
            let mut o = LookupOutcome::empty(LookupStatus::Corrupt, format!("payload_read_failed: {}", e));
            o.dep_count = manifest.dependencies.len();
            o.neg_probe_count = manifest.negative_probes.len();
            o.dep_verify_ms = dep_verify_ms;
            o.hash_ms = hash_ms;
            o.read_ms = t_read.elapsed().as_secs_f64() * 1000.0;
            o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
            return o;
        }
    };
    let read_ms = t_read.elapsed().as_secs_f64() * 1000.0;

    if (payload.len() as u64) != manifest.payload_bytes {
        let mut o = LookupOutcome::empty(
            LookupStatus::Corrupt,
            format!("payload_length_mismatch: actual={} expected={}", payload.len(), manifest.payload_bytes),
        );
        o.dep_count = manifest.dependencies.len();
        o.neg_probe_count = manifest.negative_probes.len();
        o.dep_verify_ms = dep_verify_ms;
        o.hash_ms = hash_ms;
        o.read_ms = read_ms;
        o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
        return o;
    }

    let t_ph = Instant::now();
    let actual_payload_sha = sha256_hex(&payload);
    hash_ms += t_ph.elapsed().as_secs_f64() * 1000.0;
    if actual_payload_sha != manifest.payload_sha256 {
        let mut o = LookupOutcome::empty(LookupStatus::Corrupt, "payload_sha256_mismatch");
        o.dep_count = manifest.dependencies.len();
        o.neg_probe_count = manifest.negative_probes.len();
        o.dep_verify_ms = dep_verify_ms;
        o.hash_ms = hash_ms;
        o.read_ms = read_ms;
        o.lookup_ms = t_start.elapsed().as_secs_f64() * 1000.0;
        return o;
    }

    // Best-effort LRU access timestamp refresh (never fails a valid hit if read-only or contended).
    // Guarded by a non-blocking 0ms budget lock + payload_sha256 re-check so a reader can never
    // overwrite a concurrent writer's newer manifest or recreate an evicted manifest.
    if let Ok(Some(_lru_bg)) = acquire_budget_lock_at(&ns, 0) {
        #[cfg(unix)]
        let cur_m_res = ns.read_private_file_bounded_at(&ns.entries_dir, &manifest_name, MAX_MANIFEST_BYTES);
        #[cfg(not(unix))]
        let cur_m_res = ns.read_private_file_bounded_at("entries", &manifest_name, MAX_MANIFEST_BYTES);
        if let Ok(cur_mb) = cur_m_res {
            if let Ok(mut cur_m) = serde_json::from_slice::<EntryManifest>(&cur_mb) {
                if cur_m.payload_sha256 == actual_payload_sha {
                    cur_m.last_accessed_unix_ms = now_unix_ms();
                    if let Ok(updated) = serde_json::to_vec(&cur_m) {
                        #[cfg(unix)]
                        let _ = ns.write_private_file_atomic_at(&ns.entries_dir, &manifest_name, &updated, "lru");
                        #[cfg(not(unix))]
                        let _ = ns.write_private_file_atomic_at("entries", &manifest_name, &updated, "lru");
                    }
                }
            }
        }
    }

    LookupOutcome {
        status: LookupStatus::Hit,
        reason: "verified_l2_hit".to_string(),
        payload,
        payload_sha256: actual_payload_sha,
        dep_count: manifest.dependencies.len(),
        neg_probe_count: manifest.negative_probes.len(),
        modules_elaborated: manifest.modules_elaborated,
        blackbox_modules: manifest.blackbox_modules,
        lookup_ms: t_start.elapsed().as_secs_f64() * 1000.0,
        dep_verify_ms,
        hash_ms,
        read_ms,
    }
}

fn empty_commit(status: CommitStatus, reason: impl Into<String>, write_ms: f64, hash_ms: f64) -> CommitOutcome {
    CommitOutcome {
        status,
        reason: reason.into(),
        written_bytes: 0,
        total_cache_bytes: 0,
        evicted_entries: 0,
        write_ms,
        hash_ms,
        budget_lock_wait_ms: 0.0,
        usage: CacheUsageStats::default(),
    }
}

/// Test-only commit sync/fault hooks. Strictly gated under `#[cfg(test)]` so zero fault-injection
/// code ever compiles into release `fpga_ffi` or product binaries (M3-A-R03).
#[cfg(test)]
#[allow(clippy::type_complexity)]
#[derive(Default)]
struct TestCommitHooks<'a> {
    after_ns_verified: Option<&'a dyn Fn(&VerifiedNamespace)>,
    after_payload_before_manifest: Option<&'a dyn Fn(&VerifiedNamespace) -> bool>,
    after_manifest_before_cleanup: Option<&'a dyn Fn(&VerifiedNamespace)>,
}

/// Atomically commit a validated RTLIL JSON entry into L2 with:
/// - Namespace-wide short `BudgetLock` (`_budget.lock`) preventing cross-key concurrent over-budget commits
/// - Automatic dead orphan payload & dead temp reclamation prior to budget check
/// - Total budget accounting covering ALL managed namespace storage (valid entries + inflight + temp + orphan + metadata)
/// - Active-safe LRU eviction skipping entries locked by other processes
/// - FD-anchored born-0600 atomic write (payload FIRST, then manifest) with `(dev, ino)` identity re-check.
pub fn entry_commit(cfg: &CacheConfig, manifest: EntryManifest, payload: &[u8]) -> CommitOutcome {
    #[cfg(test)]
    {
        entry_commit_internal(cfg, manifest, payload, &TestCommitHooks::default())
    }
    #[cfg(not(test))]
    {
        entry_commit_internal(cfg, manifest, payload)
    }
}

fn entry_commit_internal(
    cfg: &CacheConfig,
    mut manifest: EntryManifest,
    payload: &[u8],
    #[cfg(test)] hooks: &TestCommitHooks<'_>,
) -> CommitOutcome {
    let t_start = Instant::now();
    if !is_valid_hex_key(&manifest.synth_key_sha256) || !is_valid_hex_key(&manifest.tool_key_sha256) {
        return empty_commit(CommitStatus::InvalidInput, "invalid_hex_key", t_start.elapsed().as_secs_f64() * 1000.0, 0.0);
    }
    if payload.is_empty() {
        return empty_commit(CommitStatus::InvalidInput, "empty_payload_rejected", t_start.elapsed().as_secs_f64() * 1000.0, 0.0);
    }

    let payload_bytes = payload.len() as u64;
    if payload_bytes > cfg.max_entry_bytes {
        return empty_commit(
            CommitStatus::SkippedTooLarge,
            format!("entry_exceeds_max_entry_bytes: {} > {}", payload_bytes, cfg.max_entry_bytes),
            t_start.elapsed().as_secs_f64() * 1000.0,
            0.0,
        );
    }

    let ns = match VerifiedNamespace::open_or_create(&cfg.cache_dir) {
        Ok(p) => p,
        Err(e) => {
            return empty_commit(
                CommitStatus::IoError,
                format!("namespace_error: {}", e),
                t_start.elapsed().as_secs_f64() * 1000.0,
                0.0,
            );
        }
    };

    #[cfg(test)]
    if let Some(hook) = hooks.after_ns_verified {
        hook(&ns);
    }

    let t_h = Instant::now();
    let payload_sha = sha256_hex(payload);
    let hash_ms = t_h.elapsed().as_secs_f64() * 1000.0;

    let now_ms = now_unix_ms();
    manifest.format_version = CACHE_FORMAT_VERSION;
    manifest.payload_bytes = payload_bytes;
    manifest.payload_sha256 = payload_sha;
    if manifest.created_unix_ms == 0 {
        manifest.created_unix_ms = now_ms;
    }
    manifest.last_accessed_unix_ms = now_ms;

    let manifest_bytes = match serde_json::to_vec(&manifest) {
        Ok(b) => b,
        Err(e) => {
            return empty_commit(
                CommitStatus::InvalidInput,
                format!("manifest_serialize_failed: {}", e),
                t_start.elapsed().as_secs_f64() * 1000.0,
                hash_ms,
            );
        }
    };

    let new_entry_total = payload_bytes.saturating_add(manifest_bytes.len() as u64);
    if new_entry_total > cfg.max_total_bytes {
        return empty_commit(
            CommitStatus::SkippedTooLarge,
            format!("entry_exceeds_max_total_bytes: {} > {}", new_entry_total, cfg.max_total_bytes),
            t_start.elapsed().as_secs_f64() * 1000.0,
            hash_ms,
        );
    }

    // Acquire short namespace-wide budget lock (deadlock-free: always acquired AFTER per-key lock).
    let budget_lock = match acquire_budget_lock_at(&ns, cfg.lock_timeout_ms) {
        Ok(Some(g)) => g,
        Ok(None) => {
            return empty_commit(
                CommitStatus::SkippedBudgetInsufficient,
                "budget_lock_timeout",
                t_start.elapsed().as_secs_f64() * 1000.0,
                hash_ms,
            );
        }
        Err(e) => {
            return empty_commit(
                CommitStatus::IoError,
                format!("budget_lock_error: {}", e),
                t_start.elapsed().as_secs_f64() * 1000.0,
                hash_ms,
            );
        }
    };
    let budget_lock_wait_ms = budget_lock.wait_ms;

    // Verify namespace identity before touching any budget/eviction/write paths
    if let Err(e) = ns.verify_still_bound() {
        let mut out = empty_commit(
            CommitStatus::IoError,
            format!("namespace_rebind_failed: {}", e),
            t_start.elapsed().as_secs_f64() * 1000.0,
            hash_ms,
        );
        out.budget_lock_wait_ms = budget_lock_wait_ms;
        return out;
    }

    // Reclaim dead orphans/temps & measure full managed namespace usage under budget lock.
    let (mut usage, mut stored) =
        reclaim_and_measure_locked(&ns, true, Some(manifest.synth_key_sha256.as_str()));
    usage.budget_lock_wait_ms = budget_lock_wait_ms;

    // Subtract existing size of same key if overwriting (and existing hint if about to be removed)
    let mut existing_same_key_bytes = 0u64;
    stored.retain(|e| {
        if e.key == manifest.synth_key_sha256 {
            existing_same_key_bytes = e.total_bytes;
            false
        } else {
            true
        }
    });
    let mut effective_total = usage.total_managed_bytes.saturating_sub(existing_same_key_bytes);

    let mut evicted = 0u64;
    if effective_total.saturating_add(new_entry_total) > cfg.max_total_bytes {
        stored.sort_by(|a, b| {
            a.last_accessed_unix_ms
                .cmp(&b.last_accessed_unix_ms)
                .then(a.created_unix_ms.cmp(&b.created_unix_ms))
                .then(a.key.cmp(&b.key))
        });
        for cand in &stored {
            if effective_total.saturating_add(new_entry_total) <= cfg.max_total_bytes {
                break;
            }
            // Non-blocking lock check: NEVER evict an entry currently locked by another active process!
            let guard = match acquire_key_lock_at(&ns, &cand.key, 0) {
                Ok(Some(g)) => g,
                _ => continue,
            };
            let mname = format!("{}.manifest.json", cand.key);
            let pname = format!("{}.payload.json", cand.key);
            #[cfg(unix)]
            {
                let _ = ns.safe_remove_file_at(&ns.entries_dir, &mname);
                let _ = ns.safe_remove_file_at(&ns.entries_dir, &pname);
            }
            #[cfg(not(unix))]
            {
                let _ = ns.safe_remove_file_at("entries", &mname);
                let _ = ns.safe_remove_file_at("entries", &pname);
            }
            drop(guard);
            effective_total = effective_total.saturating_sub(cand.total_bytes);
            evicted += 1;
        }
    }

    if effective_total.saturating_add(new_entry_total) > cfg.max_total_bytes {
        let (final_usage, _) =
            reclaim_and_measure_locked(&ns, false, Some(manifest.synth_key_sha256.as_str()));
        return CommitOutcome {
            status: CommitStatus::SkippedBudgetInsufficient,
            reason: format!(
                "budget_full_active_or_overhead_pinned: used={} + new={} > max={}",
                effective_total, new_entry_total, cfg.max_total_bytes
            ),
            written_bytes: 0,
            total_cache_bytes: final_usage.total_managed_bytes,
            evicted_entries: evicted,
            write_ms: t_start.elapsed().as_secs_f64() * 1000.0,
            hash_ms,
            budget_lock_wait_ms,
            usage: final_usage,
        };
    }

    // Atomic publish: payload FIRST, then manifest (commit point), tagged with key for crash recovery.
    let payload_name = format!("{}.payload.json", manifest.synth_key_sha256);
    let manifest_name = format!("{}.manifest.json", manifest.synth_key_sha256);
    let tmp_tag = format!("entry_{}", manifest.synth_key_sha256);

    #[cfg(unix)]
    let p_write = ns.write_private_file_atomic_at(&ns.entries_dir, &payload_name, payload, &tmp_tag);
    #[cfg(not(unix))]
    let p_write = ns.write_private_file_atomic_at("entries", &payload_name, payload, &tmp_tag);

    if let Err(e) = p_write {
        let (final_usage, _) =
            reclaim_and_measure_locked(&ns, false, Some(manifest.synth_key_sha256.as_str()));
        return CommitOutcome {
            status: CommitStatus::IoError,
            reason: format!("payload_write_failed: {}", e),
            written_bytes: 0,
            total_cache_bytes: final_usage.total_managed_bytes,
            evicted_entries: evicted,
            write_ms: t_start.elapsed().as_secs_f64() * 1000.0,
            hash_ms,
            budget_lock_wait_ms,
            usage: final_usage,
        };
    }

    // Test-only controlled crash/sync point between payload publish and manifest publish
    #[cfg(test)]
    if let Some(hook) = hooks.after_payload_before_manifest {
        if !hook(&ns) {
            let (final_usage, _) = reclaim_and_measure_locked(&ns, false, None);
            return CommitOutcome {
                status: CommitStatus::IoError,
                reason: "test_hook_aborted_before_manifest".to_string(),
                written_bytes: 0,
                total_cache_bytes: final_usage.total_managed_bytes,
                evicted_entries: evicted,
                write_ms: t_start.elapsed().as_secs_f64() * 1000.0,
                hash_ms,
                budget_lock_wait_ms,
                usage: final_usage,
            };
        }
    }

    #[cfg(unix)]
    let m_write = ns.write_private_file_atomic_at(&ns.entries_dir, &manifest_name, &manifest_bytes, &tmp_tag);
    #[cfg(not(unix))]
    let m_write = ns.write_private_file_atomic_at("entries", &manifest_name, &manifest_bytes, &tmp_tag);

    if let Err(e) = m_write {
        #[cfg(unix)]
        let _ = ns.safe_remove_file_at(&ns.entries_dir, &payload_name);
        #[cfg(not(unix))]
        let _ = ns.safe_remove_file_at("entries", &payload_name);
        let (final_usage, _) =
            reclaim_and_measure_locked(&ns, false, Some(manifest.synth_key_sha256.as_str()));
        return CommitOutcome {
            status: CommitStatus::IoError,
            reason: format!("manifest_write_failed: {}", e),
            written_bytes: 0,
            total_cache_bytes: final_usage.total_managed_bytes,
            evicted_entries: evicted,
            write_ms: t_start.elapsed().as_secs_f64() * 1000.0,
            hash_ms,
            budget_lock_wait_ms,
            usage: final_usage,
        };
    }

    // Test-only controlled crash/sync point AFTER manifest commit, BEFORE hint cleanup & budget lock release
    #[cfg(test)]
    if let Some(hook) = hooks.after_manifest_before_cleanup {
        hook(&ns);
    }

    // Clean any obsolete learning hint for this key once committed
    let hint_name = format!("{}.hint.json", manifest.synth_key_sha256);
    #[cfg(unix)]
    let _ = ns.safe_remove_file_at(&ns.hints_dir, &hint_name);
    #[cfg(not(unix))]
    let _ = ns.safe_remove_file_at("hints", &hint_name);

    // Re-measure exact post-commit managed bytes under the budget lock
    let (mut post_usage, _) =
        reclaim_and_measure_locked(&ns, false, Some(manifest.synth_key_sha256.as_str()));
    post_usage.reclaimed_orphan_count = usage.reclaimed_orphan_count;
    post_usage.reclaimed_orphan_bytes = usage.reclaimed_orphan_bytes;
    post_usage.reclaimed_temp_count = usage.reclaimed_temp_count;
    post_usage.reclaimed_temp_bytes = usage.reclaimed_temp_bytes;
    post_usage.budget_lock_wait_ms = budget_lock_wait_ms;

    drop(budget_lock);

    CommitOutcome {
        status: CommitStatus::Committed,
        reason: "committed".to_string(),
        written_bytes: new_entry_total,
        total_cache_bytes: post_usage.total_managed_bytes,
        evicted_entries: evicted,
        write_ms: t_start.elapsed().as_secs_f64() * 1000.0,
        hash_ms,
        budget_lock_wait_ms,
        usage: post_usage,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, Barrier};
    use std::time::Duration;

    fn mk_temp_dir(tag: &str) -> PathBuf {
        let p = std::env::temp_dir().join(format!(
            "fpga_cache_ut_{}_{}_{}",
            tag,
            std::process::id(),
            now_unix_ms()
        ));
        let _ = fs::remove_dir_all(&p);
        fs::create_dir_all(&p).unwrap();
        p
    }

    fn walk_real_disk_bytes(dir: &Path) -> u64 {
        let mut total = 0u64;
        fn rec(p: &Path, total: &mut u64) {
            if let Ok(rd) = fs::read_dir(p) {
                for ent in rd.flatten() {
                    let fp = ent.path();
                    if let Ok(m) = fs::symlink_metadata(&fp) {
                        if m.is_dir() {
                            rec(&fp, total);
                        } else if m.is_file() {
                            *total += m.len();
                        }
                    }
                }
            }
        }
        rec(dir, &mut total);
        total
    }

    #[test]
    fn commit_lookup_hit_and_permissions() {
        let root = mk_temp_dir("hit");
        let cache_dir = root.join("cache");
        let src = root.join("top.v");
        fs::write(&src, "module top; endmodule\n").unwrap();

        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let neg = NegProbe {
            candidate_path: root.join("shadow.vh").to_string_lossy().into_owned(),
        };
        let key = sha256_hex(b"synth_key_1");
        let tool = sha256_hex(b"tool_key_1");
        let payload = br#"{"modules":{"top":{}}}"#;

        let cfg = CacheConfig::new(&cache_dir);
        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: key.clone(),
            tool_key_sha256: tool.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep],
            negative_probes: vec![neg],
            created_unix_ms: 0,
            last_accessed_unix_ms: 0,
        };

        let _lock = acquire_key_lock(&cfg, &key).unwrap().unwrap();
        let c = entry_commit(&cfg, manifest, payload);
        assert_eq!(c.status, CommitStatus::Committed);

        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let ns = cache_dir.join(fs_sec::NAMESPACE_DIR_NAME);
            assert_eq!(fs::symlink_metadata(&cache_dir).unwrap().permissions().mode() & 0o777, 0o700);
            assert_eq!(fs::symlink_metadata(&ns).unwrap().permissions().mode() & 0o777, 0o700);
            let mp = ns.join("entries").join(format!("{}.manifest.json", key));
            assert_eq!(fs::symlink_metadata(&mp).unwrap().permissions().mode() & 0o777, 0o600);
            // Filesystem real bytes MUST match total_managed_bytes!
            let real_disk = walk_real_disk_bytes(&ns);
            assert_eq!(c.usage.total_managed_bytes, real_disk);
        }

        let hit = entry_lookup(&cfg, &key, &tool);
        assert_eq!(hit.status, LookupStatus::Hit);
        assert_eq!(hit.payload, payload);

        fs::write(root.join("shadow.vh"), "// new shadow\n").unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::StaleNegativeProbeHit);

        fs::remove_file(root.join("shadow.vh")).unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::Hit);
        fs::write(&src, "module t0p; endmodule\n").unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::StaleDepChanged);

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn corrupt_payload_byte_flip_and_oversized_length_rejected() {
        let root = mk_temp_dir("corrupt");
        let cache_dir = root.join("cache");
        let src = root.join("a.v");
        fs::write(&src, "module a; endmodule\n").unwrap();
        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let key = sha256_hex(b"synth_corrupt");
        let tool = sha256_hex(b"tool_corrupt");
        let payload = br#"{"modules":{"a":{}}}"#;

        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.max_entry_bytes = 1024;
        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: key.clone(),
            tool_key_sha256: tool.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep],
            negative_probes: vec![],
            created_unix_ms: 0,
            last_accessed_unix_ms: 0,
        };
        assert_eq!(entry_commit(&cfg, manifest, payload).status, CommitStatus::Committed);

        let pp = cache_dir
            .join(fs_sec::NAMESPACE_DIR_NAME)
            .join("entries")
            .join(format!("{}.payload.json", key));
        let mut flipped = payload.to_vec();
        flipped[2] ^= 0x01;
        fs::write(&pp, &flipped).unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::Corrupt);

        let mp = cache_dir
            .join(fs_sec::NAMESPACE_DIR_NAME)
            .join("entries")
            .join(format!("{}.manifest.json", key));
        let mut m: EntryManifest = serde_json::from_slice(&fs::read(&mp).unwrap()).unwrap();
        m.payload_bytes = 999_999_999_999;
        fs::write(&mp, serde_json::to_vec(&m).unwrap()).unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::BudgetRejected);

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn budget_eviction_skips_active_locked_and_preserves_external_sentinel() {
        let root = mk_temp_dir("evict");
        let cache_dir = root.join("cache");
        fs::create_dir_all(&cache_dir).unwrap();
        let sentinel = cache_dir.join("external_sentinel.txt");
        fs::write(&sentinel, "DO_NOT_DELETE").unwrap();

        let src = root.join("s.v");
        fs::write(&src, "module s; endmodule\n").unwrap();
        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let tool = sha256_hex(b"tool_evict");
        let payload = vec![b'x'; 2000];

        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.max_entry_bytes = 4096;
        cfg.max_total_bytes = 6200; // fits ~2 entries + metadata, forces eviction on 3rd

        let k1 = sha256_hex(b"k1");
        let k2 = sha256_hex(b"k2");
        let k3 = sha256_hex(b"k3");

        let mk_m = |k: &str, ts: u64| EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: k.to_string(),
            tool_key_sha256: tool.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(&payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep.clone()],
            negative_probes: vec![],
            created_unix_ms: ts,
            last_accessed_unix_ms: ts,
        };

        assert_eq!(entry_commit(&cfg, mk_m(&k1, 100), &payload).status, CommitStatus::Committed);
        std::thread::sleep(Duration::from_millis(5));
        assert_eq!(entry_commit(&cfg, mk_m(&k2, 200), &payload).status, CommitStatus::Committed);

        let _active_k1 = acquire_key_lock(&cfg, &k1).unwrap().unwrap();
        let c3 = entry_commit(&cfg, mk_m(&k3, 300), &payload);
        assert_eq!(c3.status, CommitStatus::Committed);
        assert_eq!(c3.evicted_entries, 1);

        assert_eq!(entry_lookup(&cfg, &k1, &tool).status, LookupStatus::Hit);
        assert_eq!(entry_lookup(&cfg, &k2, &tool).status, LookupStatus::Miss);
        assert_eq!(entry_lookup(&cfg, &k3, &tool).status, LookupStatus::Hit);
        assert_eq!(fs::read_to_string(&sentinel).unwrap(), "DO_NOT_DELETE");

        let big = vec![b'y'; 5000];
        let k4 = sha256_hex(b"k4");
        assert_eq!(entry_commit(&cfg, mk_m(&k4, 400), &big).status, CommitStatus::SkippedTooLarge);

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn m1_r03_ancestor_symlink_and_toctou_swap_rejected() {
        #[cfg(unix)]
        {
            use std::os::unix::fs::symlink;
            let root = mk_temp_dir("m1_r03");
            let sentinel = root.join("external_sentinel");
            fs::create_dir_all(&sentinel).unwrap();
            fs::write(sentinel.join("keep.txt"), "UNCHANGED").unwrap();

            // 1. Ancestor symlink with NON-EXISTENT leaf -> MUST reject & sentinel untouched!
            let link_parent = root.join("link_parent");
            symlink(&sentinel, &link_parent).unwrap();
            let leaf_absent = link_parent.join("new_leaf");
            let cfg_absent = CacheConfig::new(&leaf_absent);
            let k = sha256_hex(b"k_r03");
            let t = sha256_hex(b"t_r03");
            assert_eq!(entry_lookup(&cfg_absent, &k, &t).status, LookupStatus::CacheUnavailable);
            assert_eq!(
                fs::read_dir(&sentinel).unwrap().count(),
                1,
                "sentinel directory must have zero new entries!"
            );

            // 2. Ancestor symlink with EXISTING leaf -> MUST reject & sentinel untouched!
            let existing_child = sentinel.join("existing_leaf");
            fs::create_dir_all(&existing_child).unwrap();
            let leaf_present = link_parent.join("existing_leaf");
            let cfg_present = CacheConfig::new(&leaf_present);
            assert_eq!(entry_lookup(&cfg_present, &k, &t).status, LookupStatus::CacheUnavailable);
            assert!(!existing_child.join(fs_sec::NAMESPACE_DIR_NAME).exists());

            // 3. Leaf symlink -> MUST reject!
            let leaf_link = root.join("leaf_link");
            symlink(&sentinel, &leaf_link).unwrap();
            assert_eq!(
                entry_lookup(&CacheConfig::new(&leaf_link), &k, &t).status,
                LookupStatus::CacheUnavailable
            );

            // 4. Deterministic check-then-replace TOCTOU swap between namespace verification and commit!
            let swap_dir = root.join("swap_cache");
            let moved_aside = root.join("swap_cache_old");
            let src = root.join("top.v");
            fs::write(&src, "module top; endmodule\n").unwrap();
            let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
            let payload = br#"{"modules":{"top":{}}}"#;
            let manifest = EntryManifest {
                format_version: CACHE_FORMAT_VERSION,
                synth_key_sha256: k.clone(),
                tool_key_sha256: t.clone(),
                payload_bytes: payload.len() as u64,
                payload_sha256: sha256_hex(payload),
                modules_elaborated: 1,
                blackbox_modules: 0,
                has_synthesizable_module: true,
                dependencies: vec![dep],
                negative_probes: vec![],
                created_unix_ms: 0,
                last_accessed_unix_ms: 0,
            };
            let cfg_swap = CacheConfig::new(&swap_dir);
            let c = entry_commit_internal(
                &cfg_swap,
                manifest,
                payload,
                &TestCommitHooks {
                    after_ns_verified: Some(&|_| {
                        // Deterministically swap swap_dir -> symlink to sentinel RIGHT AFTER open_or_create!
                        fs::rename(&swap_dir, &moved_aside).unwrap();
                        symlink(&sentinel, &swap_dir).unwrap();
                    }),
                    ..Default::default()
                },
            );
            assert_eq!(c.status, CommitStatus::IoError);
            assert!(
                c.reason.contains("namespace_rebind_failed") || c.reason.contains("refusing symlink"),
                "unexpected reason: {}",
                c.reason
            );
            assert!(!sentinel.join(fs_sec::NAMESPACE_DIR_NAME).exists());

            let _ = fs::remove_dir_all(&root);
        }
    }

    #[test]
    fn m1_r04_cross_key_concurrent_budget_and_orphan_reclamation() {
        let root = mk_temp_dir("m1_r04");
        let cache_dir = root.join("cache");
        let src = root.join("m.v");
        fs::write(&src, "module m; endmodule\n").unwrap();
        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let tool = sha256_hex(b"tool_r04");
        let payload = vec![b'a'; 3000];

        // Each entry is ~3.6 KB; budget 5000 B fits 1 entry, NOT 2!
        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.max_entry_bytes = 4096;
        cfg.max_total_bytes = 5000;

        let k1 = sha256_hex(b"concurrent_k1");
        let k2 = sha256_hex(b"concurrent_k2");

        let mk_m = |k: &str| EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: k.to_string(),
            tool_key_sha256: tool.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(&payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep.clone()],
            negative_probes: vec![],
            created_unix_ms: 0,
            last_accessed_unix_ms: 0,
        };

        // 1. Synchronized concurrent cross-key commit!
        let barrier = Arc::new(Barrier::new(2));
        let cfg1 = cfg.clone();
        let cfg2 = cfg.clone();
        let b1 = barrier.clone();
        let b2 = barrier.clone();
        let m1 = mk_m(&k1);
        let m2 = mk_m(&k2);
        let p1 = payload.clone();
        let p2 = payload.clone();
        let k1c = k1.clone();
        let k2c = k2.clone();

        let t1 = std::thread::spawn(move || {
            let _lk = acquire_key_lock(&cfg1, &k1c).unwrap().unwrap();
            b1.wait();
            entry_commit(&cfg1, m1, &p1)
        });
        let t2 = std::thread::spawn(move || {
            let _lk = acquire_key_lock(&cfg2, &k2c).unwrap().unwrap();
            b2.wait();
            entry_commit(&cfg2, m2, &p2)
        });
        let r1 = t1.join().unwrap();
        let r2 = t2.join().unwrap();

        let ns_dir = cache_dir.join(fs_sec::NAMESPACE_DIR_NAME);
        let disk_after = walk_real_disk_bytes(&ns_dir);
        assert!(
            disk_after <= cfg.max_total_bytes,
            "concurrent cross-key commit exceeded max_total_bytes: disk={} > max={}",
            disk_after,
            cfg.max_total_bytes
        );
        // At least one committed; the other either evicted the first or skipped due to active lock
        assert!(r1.status == CommitStatus::Committed || r2.status == CommitStatus::Committed);

        // 2. Crash after payload rename, BEFORE manifest rename -> orphan payload created!
        let k_crash = sha256_hex(b"crash_orphan_key");
        let crash_res = entry_commit_internal(
            &cfg,
            mk_m(&k_crash),
            &payload,
            &TestCommitHooks {
                after_payload_before_manifest: Some(&|_| false), // Abort right after payload write, before manifest publish!
                ..Default::default()
            },
        );
        assert_eq!(crash_res.status, CommitStatus::IoError);

        // Also plant a dead temp file from a nonexistent PID
        fs::write(ns_dir.join("tmp").join("tmp_tool_999999_1.part"), b"stale_temp_bytes").unwrap();

        // Inspect WITHOUT reclaim: orphan payload & temp MUST be visible and counted!
        let u_before = inspect_usage(&cfg, false).unwrap();
        assert!(u_before.orphan_bytes >= payload.len() as u64);
        assert!(u_before.temp_bytes >= 16);
        assert_eq!(u_before.total_managed_bytes, walk_real_disk_bytes(&ns_dir));

        // Lookup of crashed key MUST return Miss (NEVER Hit!) and sweep the dead orphan!
        let lk = entry_lookup(&cfg, &k_crash, &tool);
        assert_eq!(lk.status, LookupStatus::Miss);

        // Inspect WITH reclaim: both orphan payload & dead temp reclaimed to 0!
        let u_after = inspect_usage(&cfg, true).unwrap();
        assert_eq!(u_after.orphan_bytes, 0);
        assert_eq!(u_after.temp_bytes, 0);
        assert_eq!(u_after.total_managed_bytes, walk_real_disk_bytes(&ns_dir));

        let _ = fs::remove_dir_all(&root);
    }

    #[cfg(unix)]
    #[test]
    fn m1_r_f01_f02_symlink_dotdot_negative_probe_and_v2_isolation() {
        use std::os::unix::fs::symlink;

        let root = std::env::temp_dir().join(format!(
            "fpga_cache_m1rf_test_{}_{}",
            std::process::id(),
            now_unix_ms()
        ));
        let _ = fs::remove_dir_all(&root);
        let proj = root.join("project");
        let inc_dir = proj.join("inc");
        let real_a_next = proj.join("real_a").join("next");
        let real_b_next = proj.join("real_b").join("next");
        let cache_dir = root.join("cache");
        fs::create_dir_all(&inc_dir).unwrap();
        fs::create_dir_all(&real_a_next).unwrap();
        fs::create_dir_all(&real_b_next).unwrap();
        symlink("real_a/next", proj.join("alias")).unwrap();

        // Pre-populate legacy v2 directory to verify v3 isolates it without touching a single byte.
        let v2_ns = cache_dir.join("fpga_analyzer_yosys_l2_v2");
        fs::create_dir_all(v2_ns.join("entries")).unwrap();
        let v2_sentinel = v2_ns.join("entries").join("legacy_v2.manifest.json");
        fs::write(&v2_sentinel, b"{\"format_version\":2,\"legacy\":true}").unwrap();
        let v2_sha_before = sha256_file_hex(&v2_sentinel).unwrap().0;

        let inc_hdr = inc_dir.join("hidden.vh");
        fs::write(&inc_hdr, b"`define A 1\n").unwrap();
        let dep = snapshot_dependency(&inc_hdr.to_string_lossy(), &inc_hdr).unwrap();

        // Uncollapsed OS negative probe through symlink + `..`: project/alias/../hidden.vh
        let uncollapsed_probe = proj.join("alias").join("..").join("hidden.vh");
        let cfg = CacheConfig {
            cache_dir: cache_dir.clone(),
            max_total_bytes: 10 * 1024 * 1024,
            max_entry_bytes: 2 * 1024 * 1024,
            lock_timeout_ms: 2000,
        };
        let key = sha256_hex(b"m1rf_symlink_dotdot_key");
        let tool = sha256_hex(b"m1rf_tool");
        let payload = b"{\"modules\":{\"t\":{}}}".to_vec();
        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: key.clone(),
            tool_key_sha256: tool.clone(),
            payload_sha256: sha256_hex(&payload),
            payload_bytes: payload.len() as u64,
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            created_unix_ms: now_unix_ms(),
            last_accessed_unix_ms: now_unix_ms(),
            dependencies: vec![dep],
            negative_probes: vec![NegProbe {
                candidate_path: uncollapsed_probe.to_string_lossy().into_owned(),
            }],
        };

        let commit = entry_commit(&cfg, manifest, &payload);
        assert_eq!(commit.status, CommitStatus::Committed);

        // Verify v2 untouched and v3 hit before adding real_a/hidden.vh
        assert_eq!(sha256_file_hex(&v2_sentinel).unwrap().0, v2_sha_before);
        let hit1 = entry_lookup(&cfg, &key, &tool);
        assert_eq!(hit1.status, LookupStatus::Hit);

        // Add real_a/hidden.vh -> uncollapsed probe project/alias/../hidden.vh MUST trigger StaleNegativeProbeHit!
        let real_a_hdr = proj.join("real_a").join("hidden.vh");
        fs::write(&real_a_hdr, b"`define A 2\n").unwrap();
        let stale1 = entry_lookup(&cfg, &key, &tool);
        assert_eq!(stale1.status, LookupStatus::StaleNegativeProbeHit);

        // Remove real_a/hidden.vh -> entry valid again
        fs::remove_file(&real_a_hdr).unwrap();
        let hit2 = entry_lookup(&cfg, &key, &tool);
        assert_eq!(hit2.status, LookupStatus::Hit);

        // Re-point alias -> real_b/next where real_b/hidden.vh exists -> MUST trigger StaleNegativeProbeHit!
        fs::write(proj.join("real_b").join("hidden.vh"), b"`define A 3\n").unwrap();
        fs::remove_file(proj.join("alias")).unwrap();
        symlink("real_b/next", proj.join("alias")).unwrap();
        let stale2 = entry_lookup(&cfg, &key, &tool);
        assert_eq!(stale2.status, LookupStatus::StaleNegativeProbeHit);

        // Confirm v2 still untouched after all v3 operations
        assert_eq!(sha256_file_hex(&v2_sentinel).unwrap().0, v2_sha_before);
        let _ = fs::remove_dir_all(&root);
    }

    #[cfg(windows)]
    fn create_windows_junction(link: &Path, target: &Path) {
        let status = std::process::Command::new("cmd")
            .args([
                "/C",
                "mklink",
                "/J",
                &link.to_string_lossy(),
                &target.to_string_lossy(),
            ])
            .status()
            .expect("spawn cmd /C mklink /J");
        assert!(status.success(), "mklink /J {:?} -> {:?} failed", link, target);
    }

    #[cfg(windows)]
    #[test]
    fn m3_a_windows_reparse_point_hardlink_and_toctou_guards() {
        let root = mk_temp_dir("m3a_win_sec");
        let sentinel = root.join("external_sentinel");
        fs::create_dir_all(&sentinel).unwrap();
        fs::write(sentinel.join("keep.txt"), "UNCHANGED").unwrap();

        let k = sha256_hex(b"k_win_sec");
        let t = sha256_hex(b"t_win_sec");

        // WFS-01 / WFS-02: Ancestor Junction with absent and existing leaf -> MUST reject & sentinel untouched!
        let junc_parent = root.join("junc_parent");
        create_windows_junction(&junc_parent, &sentinel);
        let leaf_absent = junc_parent.join("new_leaf");
        assert_eq!(
            entry_lookup(&CacheConfig::new(&leaf_absent), &k, &t).status,
            LookupStatus::CacheUnavailable
        );
        assert_eq!(fs::read_dir(&sentinel).unwrap().count(), 1);

        let existing_child = sentinel.join("existing_leaf");
        fs::create_dir_all(&existing_child).unwrap();
        assert_eq!(
            entry_lookup(&CacheConfig::new(&junc_parent.join("existing_leaf")), &k, &t).status,
            LookupStatus::CacheUnavailable
        );
        assert!(!existing_child.join(fs_sec::NAMESPACE_DIR_NAME).exists());

        // WFS-03: Leaf Junction -> MUST reject!
        let leaf_junc = root.join("leaf_junc");
        create_windows_junction(&leaf_junc, &sentinel);
        assert_eq!(
            entry_lookup(&CacheConfig::new(&leaf_junc), &k, &t).status,
            LookupStatus::CacheUnavailable
        );

        // WFS-05: Subdir replaced by Junction -> MUST reject!
        let sub_cache = root.join("sub_cache");
        let sub_entries = sub_cache.join(fs_sec::NAMESPACE_DIR_NAME).join("entries");
        fs::create_dir_all(sub_cache.join(fs_sec::NAMESPACE_DIR_NAME)).unwrap();
        create_windows_junction(&sub_entries, &sentinel);
        assert_eq!(
            entry_lookup(&CacheConfig::new(&sub_cache), &k, &t).status,
            LookupStatus::CacheUnavailable
        );

        // WFS-06: Hard link planted as cache manifest -> MUST be rejected (not Hit)!
        let hl_cache = root.join("hl_cache");
        let cfg_hl = CacheConfig::new(&hl_cache);
        let src = root.join("top.v");
        fs::write(&src, "module top; endmodule\n").unwrap();
        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let payload = br#"{"modules":{"top":{}}}"#;
        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: k.clone(),
            tool_key_sha256: t.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep.clone()],
            negative_probes: vec![],
            created_unix_ms: 0,
            last_accessed_unix_ms: 0,
        };
        assert_eq!(entry_commit(&cfg_hl, manifest.clone(), payload).status, CommitStatus::Committed);
        let mp = hl_cache
            .join(fs_sec::NAMESPACE_DIR_NAME)
            .join("entries")
            .join(format!("{}.manifest.json", k));
        let hardlink_alias = root.join("manifest_hardlink_alias.json");
        fs::hard_link(&mp, &hardlink_alias).unwrap();
        assert_eq!(entry_lookup(&cfg_hl, &k, &t).status, LookupStatus::Corrupt);
        fs::remove_file(&hardlink_alias).unwrap();
        assert_eq!(entry_lookup(&cfg_hl, &k, &t).status, LookupStatus::Hit);

        // TOCTOU swap: replace cache_root with Junction right after open_or_create!
        let swap_dir = root.join("swap_cache");
        let moved_aside = root.join("swap_cache_old");
        let cfg_swap = CacheConfig::new(&swap_dir);
        let c = entry_commit_internal(
            &cfg_swap,
            manifest,
            payload,
            &TestCommitHooks {
                after_ns_verified: Some(&|_| {
                    fs::rename(&swap_dir, &moved_aside).unwrap();
                    create_windows_junction(&swap_dir, &sentinel);
                }),
                ..Default::default()
            },
        );
        assert_eq!(c.status, CommitStatus::IoError);
        assert!(
            c.reason.contains("namespace_rebind_failed") || c.reason.contains("reparse"),
            "unexpected reason: {}",
            c.reason
        );
        assert!(!sentinel.join(fs_sec::NAMESPACE_DIR_NAME).exists());

        // Cleanup junctions cleanly before remove_dir_all
        let _ = fs::remove_dir(&junc_parent);
        let _ = fs::remove_dir(&leaf_junc);
        let _ = fs::remove_dir(&sub_entries);
        let _ = fs::remove_dir(&swap_dir);
        let _ = fs::remove_dir_all(&root);
    }

    #[cfg(windows)]
    #[test]
    fn m3_a_windows_lock_exclusion_timeout_and_readonly_error() {
        let root = mk_temp_dir("m3a_win_lock");
        let cache_dir = root.join("cache");
        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.lock_timeout_ms = 60;
        let k = sha256_hex(b"win_lock_key");

        // First acquire succeeds
        let lk1 = acquire_key_lock(&cfg, &k).unwrap();
        assert!(lk1.is_some(), "initial lock acquire must succeed");

        // Second non-blocking/short-timeout acquire MUST return Ok(None) (not fake success!)
        let lk2 = acquire_key_lock(&cfg, &k).unwrap();
        assert!(lk2.is_none(), "second lock acquire while held must time out with Ok(None)");

        // Release first lock -> reacquire succeeds
        drop(lk1);
        let lk3 = acquire_key_lock(&cfg, &k).unwrap();
        assert!(lk3.is_some(), "reacquire after release must succeed");
        drop(lk3);

        // Read-only lock file MUST return Err(PermissionDenied), never fake success!
        let lock_file = cache_dir
            .join(fs_sec::NAMESPACE_DIR_NAME)
            .join("locks")
            .join(format!("{}.lock", k));
        let mut perms = fs::metadata(&lock_file).unwrap().permissions();
        perms.set_readonly(true);
        fs::set_permissions(&lock_file, perms).unwrap();
        let ro_res = acquire_key_lock(&cfg, &k);
        assert!(ro_res.is_err(), "read-only lock file must return explicit error");

        let mut perms_rw = fs::metadata(&lock_file).unwrap().permissions();
        perms_rw.set_readonly(false);
        fs::set_permissions(&lock_file, perms_rw).unwrap();
        let _ = fs::remove_dir_all(&root);
    }

    #[cfg(windows)]
    #[test]
    fn m3_a_windows_junction_dotdot_negative_probe_and_v2_isolation() {
        let root = mk_temp_dir("m3a_win_junc_probe");
        let proj = root.join("project");
        let inc_dir = proj.join("inc");
        let real_a = proj.join("real_a");
        let real_b = proj.join("real_b");
        let cache_dir = root.join("cache");
        fs::create_dir_all(&inc_dir).unwrap();
        fs::create_dir_all(&real_a).unwrap();
        fs::create_dir_all(&real_b).unwrap();
        // On Windows, Win32 resolves `alias\hidden.vh` through NTFS Junction `alias -> real_a`,
        // while `alias\..\hidden.vh` collapses lexically per Win32 GetFullPathNameW to `proj\hidden.vh`.
        create_windows_junction(&proj.join("alias"), &real_a);

        let v2_ns = cache_dir.join("fpga_analyzer_yosys_l2_v2");
        fs::create_dir_all(v2_ns.join("entries")).unwrap();
        let v2_sentinel = v2_ns.join("entries").join("legacy_v2.manifest.json");
        fs::write(&v2_sentinel, b"{\"format_version\":2,\"legacy\":true}").unwrap();
        let v2_sha_before = sha256_file_hex(&v2_sentinel).unwrap().0;

        let inc_hdr = inc_dir.join("hidden.vh");
        fs::write(&inc_hdr, b"`define A 1\n").unwrap();
        let dep = snapshot_dependency(&inc_hdr.to_string_lossy(), &inc_hdr).unwrap();

        let junc_probe = proj.join("alias").join("hidden.vh");
        let cfg = CacheConfig::new(&cache_dir);
        let key = sha256_hex(b"m3a_win_junc_probe_key");
        let tool = sha256_hex(b"m3a_win_tool");
        let payload = b"{\"modules\":{\"t\":{}}}".to_vec();
        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: key.clone(),
            tool_key_sha256: tool.clone(),
            payload_sha256: sha256_hex(&payload),
            payload_bytes: payload.len() as u64,
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            created_unix_ms: now_unix_ms(),
            last_accessed_unix_ms: now_unix_ms(),
            dependencies: vec![dep],
            negative_probes: vec![NegProbe {
                candidate_path: junc_probe.to_string_lossy().into_owned(),
            }],
        };

        assert_eq!(entry_commit(&cfg, manifest, &payload).status, CommitStatus::Committed);
        assert_eq!(sha256_file_hex(&v2_sentinel).unwrap().0, v2_sha_before);
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::Hit);

        // Add real_a\hidden.vh -> probe `project\alias\hidden.vh` MUST trigger StaleNegativeProbeHit!
        let real_a_hdr = real_a.join("hidden.vh");
        fs::write(&real_a_hdr, b"`define A 2\n").unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::StaleNegativeProbeHit);

        fs::remove_file(&real_a_hdr).unwrap();
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::Hit);

        // Repoint NTFS Junction `alias` -> `real_b` where `real_b\hidden.vh` exists -> MUST invalidate!
        fs::write(real_b.join("hidden.vh"), b"`define A 3\n").unwrap();
        fs::remove_dir(proj.join("alias")).unwrap();
        create_windows_junction(&proj.join("alias"), &real_b);
        assert_eq!(entry_lookup(&cfg, &key, &tool).status, LookupStatus::StaleNegativeProbeHit);

        assert_eq!(sha256_file_hex(&v2_sentinel).unwrap().0, v2_sha_before);
        let _ = fs::remove_dir(proj.join("alias"));
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn m3_a_r02_windows_volume_policy_branches() {
        use fs_sec::{
            validate_windows_volume_policy, WindowsVolumeProbe, WIN_DRIVE_CDROM, WIN_DRIVE_FIXED,
            WIN_DRIVE_REMOTE, WIN_DRIVE_REMOVABLE, WIN_DRIVE_UNKNOWN, WIN_FILE_PERSISTENT_ACLS,
        };

        // 1. Local fixed NTFS with persistent ACLs -> ACCEPTED
        let ok_ntfs = WindowsVolumeProbe {
            drive_root: "C:\\".to_string(),
            drive_type: WIN_DRIVE_FIXED,
            fs_name: Some("NTFS".to_string()),
            fs_flags: Some(WIN_FILE_PERSISTENT_ACLS),
            query_error: None,
        };
        assert!(validate_windows_volume_policy(&ok_ntfs).is_ok());

        // 2. Mapped network drive (DRIVE_REMOTE) -> REJECTED
        let remote = WindowsVolumeProbe {
            drive_root: "Z:\\".to_string(),
            drive_type: WIN_DRIVE_REMOTE,
            fs_name: None,
            fs_flags: None,
            query_error: None,
        };
        let err_remote = validate_windows_volume_policy(&remote).unwrap_err();
        assert_eq!(err_remote.kind(), std::io::ErrorKind::PermissionDenied);
        assert!(err_remote.to_string().contains("DRIVE_REMOTE"));

        // 3. Non-NTFS filesystems (FAT32 / exFAT) -> REJECTED
        for fs_kind in ["FAT32", "exFAT", "ReFS"] {
            let non_ntfs = WindowsVolumeProbe {
                drive_root: "E:\\".to_string(),
                drive_type: WIN_DRIVE_FIXED,
                fs_name: Some(fs_kind.to_string()),
                fs_flags: Some(WIN_FILE_PERSISTENT_ACLS),
                query_error: None,
            };
            let err = validate_windows_volume_policy(&non_ntfs).unwrap_err();
            assert_eq!(err.kind(), std::io::ErrorKind::PermissionDenied);
            assert!(err.to_string().contains(fs_kind));
        }

        // 4. NTFS missing FILE_PERSISTENT_ACLS -> REJECTED
        let no_acls = WindowsVolumeProbe {
            drive_root: "D:\\".to_string(),
            drive_type: WIN_DRIVE_FIXED,
            fs_name: Some("NTFS".to_string()),
            fs_flags: Some(0),
            query_error: None,
        };
        let err_acls = validate_windows_volume_policy(&no_acls).unwrap_err();
        assert_eq!(err_acls.kind(), std::io::ErrorKind::PermissionDenied);
        assert!(err_acls.to_string().contains("FILE_PERSISTENT_ACLS"));

        // 5. GetVolumeInformationW failure -> REJECTED
        let query_fail = WindowsVolumeProbe {
            drive_root: "C:\\".to_string(),
            drive_type: WIN_DRIVE_FIXED,
            fs_name: None,
            fs_flags: None,
            query_error: Some("os error 21: device not ready".to_string()),
        };
        let err_qf = validate_windows_volume_policy(&query_fail).unwrap_err();
        assert_eq!(err_qf.kind(), std::io::ErrorKind::PermissionDenied);
        assert!(err_qf.to_string().contains("volume information query failed"));

        // 6. Unknown / removable / CDROM drive types -> REJECTED
        for dt in [WIN_DRIVE_UNKNOWN, WIN_DRIVE_REMOVABLE, WIN_DRIVE_CDROM] {
            let other = WindowsVolumeProbe {
                drive_root: "F:\\".to_string(),
                drive_type: dt,
                fs_name: Some("NTFS".to_string()),
                fs_flags: Some(WIN_FILE_PERSISTENT_ACLS),
                query_error: None,
            };
            assert_eq!(
                validate_windows_volume_policy(&other).unwrap_err().kind(),
                std::io::ErrorKind::PermissionDenied
            );
        }
    }

    #[cfg(windows)]
    fn run_icacls(args: &[&str]) {
        let out = std::process::Command::new("icacls")
            .args(args)
            .output()
            .expect("spawn icacls");
        assert!(
            out.status.success(),
            "icacls {:?} failed: stdout={} stderr={}",
            args,
            String::from_utf8_lossy(&out.stdout),
            String::from_utf8_lossy(&out.stderr)
        );
    }

    #[cfg(windows)]
    #[test]
    fn m3_a_r01_r02_windows_acl_owner_and_volume_boundary() {
        let root = mk_temp_dir("m3a_r01_acl");
        let src = root.join("top.v");
        fs::write(&src, "module top; endmodule\n").unwrap();
        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let k = sha256_hex(b"r01_acl_key");
        let t = sha256_hex(b"r01_acl_tool");
        let payload = br#"{"modules":{"top":{}}}"#;
        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: k.clone(),
            tool_key_sha256: t.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep],
            negative_probes: vec![],
            created_unix_ms: 0,
            last_accessed_unix_ms: 0,
        };

        // Case 1: Born-private auto-created cache directory -> commit & lookup succeed!
        let private_cache = root.join("born_private_cache");
        let cfg_priv = CacheConfig::new(&private_cache);
        assert_eq!(
            entry_commit(&cfg_priv, manifest.clone(), payload).status,
            CommitStatus::Committed
        );
        assert_eq!(entry_lookup(&cfg_priv, &k, &t).status, LookupStatus::Hit);

        // Case 2: Isolated fixture dir granted Everyone:(OI)(CI)(M) -> MUST reject without writing/evicting!
        let world_dir = root.join("world_writable_cache");
        fs::create_dir_all(&world_dir).unwrap();
        let world_sentinel = world_dir.join("sentinel.txt");
        fs::write(&world_sentinel, "KEEP_INTACT").unwrap();
        run_icacls(&[&world_dir.to_string_lossy(), "/grant", "*S-1-1-0:(OI)(CI)(M)"]);
        let cfg_world = CacheConfig::new(&world_dir);
        let lk_world = entry_lookup(&cfg_world, &k, &t);
        assert_eq!(lk_world.status, LookupStatus::CacheUnavailable);
        assert!(
            lk_world.reason.contains("untrusted writable DACL"),
            "unexpected reason: {}",
            lk_world.reason
        );
        let cm_world = entry_commit(&cfg_world, manifest.clone(), payload);
        assert_eq!(cm_world.status, CommitStatus::IoError);
        assert!(
            !world_dir.join(fs_sec::NAMESPACE_DIR_NAME).exists(),
            "must not create namespace in untrusted world-writable dir"
        );
        assert_eq!(fs::read_to_string(&world_sentinel).unwrap(), "KEEP_INTACT");

        // Case 3: Inherited untrusted permission (parent grants BUILTIN\Users:(OI)(CI)(M)) -> child MUST reject!
        let inh_parent = root.join("inherited_users_parent");
        fs::create_dir_all(&inh_parent).unwrap();
        run_icacls(&[&inh_parent.to_string_lossy(), "/grant", "*S-1-5-32-545:(OI)(CI)(M)"]);
        let inh_child = inh_parent.join("child_cache");
        fs::create_dir_all(&inh_child).unwrap();
        let lk_inh = entry_lookup(&CacheConfig::new(&inh_child), &k, &t);
        assert_eq!(lk_inh.status, LookupStatus::CacheUnavailable);
        assert!(
            lk_inh.reason.contains("inherited=true"),
            "expected inherited=true reason, got: {}",
            lk_inh.reason
        );
        assert!(!inh_child.join(fs_sec::NAMESPACE_DIR_NAME).exists());

        // Case 4: Access-denied directory (`Everyone:(OI)(CI)(F)` denied) -> MUST reject cleanly!
        // Note: Per Windows NT SeAccessCheck, an object's owner implicitly retains READ_CONTROL/WRITE_DAC
        // even when (RC) is explicitly denied; denying (OI)(CI)(F) denies directory traversal/creation/read/write.
        let denied_dir = root.join("access_denied_cache");
        fs::create_dir_all(&denied_dir).unwrap();
        let denied_sentinel = denied_dir.join("keep.txt");
        fs::write(&denied_sentinel, "DENIED_KEEP").unwrap();
        run_icacls(&[&denied_dir.to_string_lossy(), "/deny", "*S-1-1-0:(OI)(CI)(F)"]);
        let lk_denied = entry_lookup(&CacheConfig::new(&denied_dir), &k, &t);
        assert_eq!(lk_denied.status, LookupStatus::CacheUnavailable);
        assert_eq!(
            entry_commit(&CacheConfig::new(&denied_dir), manifest.clone(), payload).status,
            CommitStatus::IoError
        );
        // Restore permissions (owner retains implicit WRITE_DAC) and verify sentinel untouched.
        run_icacls(&[&denied_dir.to_string_lossy(), "/remove:d", "*S-1-1-0"]);
        assert!(!denied_dir.join(fs_sec::NAMESPACE_DIR_NAME).exists());
        assert_eq!(fs::read_to_string(&denied_sentinel).unwrap(), "DENIED_KEEP");

        // Case 4b: Untrusted owner SID (NT AUTHORITY\SYSTEM, S-1-5-18 != TokenUser/TokenOwner)
        // plus non-owner READ_CONTROL denial when host privilege allows `/setowner`.
        let owner_dir = root.join("other_owner_cache");
        fs::create_dir_all(&owner_dir).unwrap();
        let setowner_out = std::process::Command::new("icacls")
            .args([&owner_dir.to_string_lossy(), "/setowner", "*S-1-5-18"])
            .output()
            .expect("spawn icacls /setowner");
        if setowner_out.status.success() {
            let lk_owner = entry_lookup(&CacheConfig::new(&owner_dir), &k, &t);
            assert_eq!(lk_owner.status, LookupStatus::CacheUnavailable);
            assert!(
                lk_owner.reason.contains("untrusted owner SID"),
                "expected untrusted owner SID reason, got: {}",
                lk_owner.reason
            );
            assert_eq!(
                entry_commit(&CacheConfig::new(&owner_dir), manifest.clone(), payload).status,
                CommitStatus::IoError
            );
            // Now that current user is NOT owner, denying READ_CONTROL blocks GetSecurityInfo/open!
            run_icacls(&[&owner_dir.to_string_lossy(), "/deny", "*S-1-1-0:(RC)"]);
            let lk_rc = entry_lookup(&CacheConfig::new(&owner_dir), &k, &t);
            assert_eq!(lk_rc.status, LookupStatus::CacheUnavailable);
            // Restore ownership to Administrators and remove deny ACE before cleanup.
            let _ = std::process::Command::new("icacls")
                .args([&owner_dir.to_string_lossy(), "/setowner", "*S-1-5-32-544"])
                .output();
            let _ = std::process::Command::new("icacls")
                .args([&owner_dir.to_string_lossy(), "/remove:d", "*S-1-1-0"])
                .output();
        } else {
            eprintln!(
                "[M3-A-R01] icacls /setowner unavailable in current privilege context: {}",
                String::from_utf8_lossy(&setowner_out.stderr)
            );
        }

        // Case 5: Post-open ACL weakening between open_or_create and commit -> verify_still_bound() MUST catch!
        let weaken_dir = root.join("post_open_weaken");
        let weaken_dir_clone = weaken_dir.clone();
        let c_weaken = entry_commit_internal(
            &CacheConfig::new(&weaken_dir),
            manifest.clone(),
            payload,
            &TestCommitHooks {
                after_ns_verified: Some(&move |_| {
                    run_icacls(&[
                        &weaken_dir_clone.to_string_lossy(),
                        "/grant",
                        "*S-1-1-0:(OI)(CI)(M)",
                    ]);
                }),
                ..Default::default()
            },
        );
        assert_eq!(c_weaken.status, CommitStatus::IoError);
        assert!(
            c_weaken.reason.contains("untrusted writable DACL")
                || c_weaken.reason.contains("namespace_rebind_failed"),
            "unexpected post-open weaken reason: {}",
            c_weaken.reason
        );

        // Case 6: Single-file ACL weakening on manifest -> entry_lookup & entry_commit MUST reject!
        let mp = private_cache
            .join(fs_sec::NAMESPACE_DIR_NAME)
            .join("entries")
            .join(format!("{}.manifest.json", k));
        run_icacls(&[&mp.to_string_lossy(), "/grant", "*S-1-1-0:(M)"]);
        let lk_file_weak = entry_lookup(&cfg_priv, &k, &t);
        assert_ne!(lk_file_weak.status, LookupStatus::Hit);
        assert!(
            lk_file_weak.reason.contains("untrusted writable DACL"),
            "unexpected file weaken reason: {}",
            lk_file_weak.reason
        );
        let cm_file_weak = entry_commit(&cfg_priv, manifest.clone(), payload);
        assert_eq!(cm_file_weak.status, CommitStatus::IoError);
        run_icacls(&[&mp.to_string_lossy(), "/remove:g", "*S-1-1-0"]);
        assert_eq!(
            entry_commit(&cfg_priv, manifest.clone(), payload).status,
            CommitStatus::Committed
        );
        assert_eq!(entry_lookup(&cfg_priv, &k, &t).status, LookupStatus::Hit);

        // Case 7: M3-A-R02 injectable volume probe overrides via full open_or_create/lookup/commit path!
        let vol_cache = root.join("vol_probe_cache");
        for probe in [
            fs_sec::WindowsVolumeProbe {
                drive_root: "Z:\\".to_string(),
                drive_type: fs_sec::WIN_DRIVE_REMOTE,
                fs_name: None,
                fs_flags: None,
                query_error: None,
            },
            fs_sec::WindowsVolumeProbe {
                drive_root: "E:\\".to_string(),
                drive_type: fs_sec::WIN_DRIVE_FIXED,
                fs_name: Some("FAT32".to_string()),
                fs_flags: Some(0),
                query_error: None,
            },
            fs_sec::WindowsVolumeProbe {
                drive_root: "C:\\".to_string(),
                drive_type: fs_sec::WIN_DRIVE_FIXED,
                fs_name: None,
                fs_flags: None,
                query_error: Some("simulated GetVolumeInformationW failure".to_string()),
            },
        ] {
            fs_sec::set_test_win_volume_probe_override(Some(probe));
            let lk_vol = entry_lookup(&CacheConfig::new(&vol_cache), &k, &t);
            let cm_vol = entry_commit(&CacheConfig::new(&vol_cache), manifest.clone(), payload);
            fs_sec::set_test_win_volume_probe_override(None);
            assert_eq!(lk_vol.status, LookupStatus::CacheUnavailable);
            assert_eq!(cm_vol.status, CommitStatus::IoError);
            assert!(!vol_cache.exists(), "must not create cache dir on rejected volume");
        }

        // Cleanup test fixtures (never touched any user dirs)
        let _ = fs::remove_dir_all(&root);
    }

    fn wait_for_file_exists(path: &Path, timeout_ms: u64) -> bool {
        let deadline = Instant::now() + Duration::from_millis(timeout_ms);
        while Instant::now() < deadline {
            if path.is_file() {
                return true;
            }
            std::thread::sleep(Duration::from_millis(5));
        }
        path.is_file()
    }

    #[test]
    #[ignore]
    fn m3_a_r03_crash_worker() {
        let stage = std::env::var("FPGA_M3AR03_CRASH_STAGE").expect("CRASH_STAGE env");
        let cache_dir = PathBuf::from(std::env::var("FPGA_M3AR03_CACHE_DIR").expect("CACHE_DIR env"));
        let src_path = PathBuf::from(std::env::var("FPGA_M3AR03_SRC_PATH").expect("SRC_PATH env"));
        let ready_file = PathBuf::from(std::env::var("FPGA_M3AR03_READY_FILE").expect("READY_FILE env"));
        let key = std::env::var("FPGA_M3AR03_KEY").expect("KEY env");
        let tool = std::env::var("FPGA_M3AR03_TOOL").expect("TOOL env");

        let dep = snapshot_dependency(&src_path.to_string_lossy(), &src_path).unwrap();
        let payload = vec![b'P'; 4096];
        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.max_entry_bytes = 64 * 1024;
        cfg.max_total_bytes = 64 * 1024;
        cfg.lock_timeout_ms = 5_000;

        let manifest = EntryManifest {
            format_version: CACHE_FORMAT_VERSION,
            synth_key_sha256: key.clone(),
            tool_key_sha256: tool.clone(),
            payload_bytes: payload.len() as u64,
            payload_sha256: sha256_hex(&payload),
            modules_elaborated: 1,
            blackbox_modules: 0,
            has_synthesizable_module: true,
            dependencies: vec![dep],
            negative_probes: vec![],
            created_unix_ms: 0,
            last_accessed_unix_ms: 0,
        };

        // Pre-seed a hint file so stage 3 can prove crash happened AFTER manifest publish, BEFORE hint cleanup.
        let _ = hint_store(
            &cfg,
            HintRecord {
                format_version: CACHE_FORMAT_VERSION,
                synth_key_sha256: key.clone(),
                tool_key_sha256: tool.clone(),
                discovered_paths: vec![src_path.to_string_lossy().into_owned()],
                created_unix_ms: 0,
            },
        );

        let _key_lock = acquire_key_lock(&cfg, &key).unwrap().unwrap();
        let ready_clone = ready_file.clone();
        let pid = std::process::id();

        let write_ready_marker_atomic = |target: &Path, payload_str: String| {
            let tmp_path = target.with_extension("json.tmp");
            if let Ok(mut f) = fs::File::create(&tmp_path) {
                let _ = std::io::Write::write_all(&mut f, payload_str.as_bytes());
                let _ = f.sync_all();
                drop(f);
                let _ = fs::rename(&tmp_path, target);
            }
        };

        match stage.as_str() {
            "mid_tmp_write" => {
                let stage_clone = stage.clone();
                fs_sec::set_test_mid_tmp_write_hook(Some(Box::new(move |tmp_name: &str| {
                    let marker = serde_json::json!({
                        "stage": stage_clone,
                        "pid": pid,
                        "tmp_name": tmp_name,
                    });
                    write_ready_marker_atomic(&ready_clone, marker.to_string());
                    // Block indefinitely until parent hard-kills this process (TerminateProcess / SIGKILL).
                    std::thread::sleep(Duration::from_secs(60));
                })));
                let _ = entry_commit_internal(&cfg, manifest, &payload, &TestCommitHooks::default());
                fs_sec::set_test_mid_tmp_write_hook(None);
            }
            "after_payload_before_manifest" => {
                let key_c = key.clone();
                let stage_c = stage.clone();
                let _ = entry_commit_internal(
                    &cfg,
                    manifest,
                    &payload,
                    &TestCommitHooks {
                        after_payload_before_manifest: Some(&move |ns| {
                            let payload_path = ns.ns_path.join("entries").join(format!("{}.payload.json", key_c));
                            let manifest_path = ns.ns_path.join("entries").join(format!("{}.manifest.json", key_c));
                            let marker = serde_json::json!({
                                "stage": stage_c,
                                "pid": pid,
                                "payload_exists": payload_path.is_file(),
                                "manifest_exists": manifest_path.is_file(),
                            });
                            write_ready_marker_atomic(&ready_clone, marker.to_string());
                            std::thread::sleep(Duration::from_secs(60));
                            true
                        }),
                        ..Default::default()
                    },
                );
            }
            "after_manifest_before_cleanup" => {
                let key_c = key.clone();
                let stage_c = stage.clone();
                let _ = entry_commit_internal(
                    &cfg,
                    manifest,
                    &payload,
                    &TestCommitHooks {
                        after_manifest_before_cleanup: Some(&move |ns| {
                            let payload_path = ns.ns_path.join("entries").join(format!("{}.payload.json", key_c));
                            let manifest_path = ns.ns_path.join("entries").join(format!("{}.manifest.json", key_c));
                            let hint_path = ns.ns_path.join("hints").join(format!("{}.hint.json", key_c));
                            let marker = serde_json::json!({
                                "stage": stage_c,
                                "pid": pid,
                                "payload_exists": payload_path.is_file(),
                                "manifest_exists": manifest_path.is_file(),
                                "hint_exists": hint_path.is_file(),
                            });
                            write_ready_marker_atomic(&ready_clone, marker.to_string());
                            std::thread::sleep(Duration::from_secs(60));
                        }),
                        ..Default::default()
                    },
                );
            }
            other => panic!("unknown crash stage: {}", other),
        }
    }

    #[test]
    fn m3_a_r03_three_point_real_process_termination_recovery() {
        let root = mk_temp_dir("m3a_r03_crash");
        let exe = std::env::current_exe().expect("current_exe");
        let src = root.join("crash_top.v");
        fs::write(&src, "module crash_top; endmodule\n").unwrap();
        let dep = snapshot_dependency(&src.to_string_lossy(), &src).unwrap();
        let tool = sha256_hex(b"r03_crash_tool");
        let expected_payload = vec![b'P'; 4096];
        let expected_sha = sha256_hex(&expected_payload);

        let mut records = Vec::new();

        for stage in [
            "mid_tmp_write",
            "after_payload_before_manifest",
            "after_manifest_before_cleanup",
        ] {
            let cache_dir = root.join(format!("cache_{}", stage));
            let ready_file = root.join(format!("ready_{}.json", stage));
            let key = sha256_hex(format!("r03_crash_key_{}", stage).as_bytes());
            let mut cfg = CacheConfig::new(&cache_dir);
            cfg.max_entry_bytes = 64 * 1024;
            cfg.max_total_bytes = 64 * 1024;
            cfg.lock_timeout_ms = 2_000;

            let mut child = std::process::Command::new(&exe)
                .args(["--exact", "tests::m3_a_r03_crash_worker", "--ignored", "--nocapture"])
                .env("FPGA_M3AR03_CRASH_STAGE", stage)
                .env("FPGA_M3AR03_CACHE_DIR", &cache_dir)
                .env("FPGA_M3AR03_SRC_PATH", &src)
                .env("FPGA_M3AR03_READY_FILE", &ready_file)
                .env("FPGA_M3AR03_KEY", &key)
                .env("FPGA_M3AR03_TOOL", &tool)
                .spawn()
                .expect("spawn crash worker");

            let deadline = std::time::Instant::now() + Duration::from_millis(15_000);
            let mut ready_parsed: Option<(String, serde_json::Value)> = None;
            while std::time::Instant::now() < deadline {
                if let Ok(txt) = fs::read_to_string(&ready_file) {
                    if !txt.is_empty() {
                        if let Ok(val) = serde_json::from_str::<serde_json::Value>(&txt) {
                            ready_parsed = Some((txt, val));
                            break;
                        }
                    }
                }
                std::thread::sleep(Duration::from_millis(10));
            }
            let (marker_text, marker_json) = match ready_parsed {
                Some(pair) => pair,
                None => {
                    let _ = child.kill();
                    let _ = child.wait();
                    panic!("crash worker did not publish valid ready JSON at sync point '{}' in time", stage);
                }
            };

            // Verify the child REALLY holds the key lock while paused at the sync point!
            let mut zero_cfg = cfg.clone();
            zero_cfg.lock_timeout_ms = 0;
            let contended = acquire_key_lock(&zero_cfg, &key).unwrap();
            assert!(
                contended.is_none(),
                "expected key lock held by live child at sync point '{}'",
                stage
            );

            // Hard-kill the writer process (TerminateProcess on Windows / SIGKILL on Unix)!
            let child_pid = child.id();
            child.kill().expect("hard kill child process");
            let exit_status = child.wait().expect("wait killed child");
            assert!(
                !exit_status.success(),
                "killed child at '{}' unexpectedly exited with success",
                stage
            );

            // Lock MUST be immediately released by OS after process termination!
            let post_kill_lock = acquire_key_lock(&zero_cfg, &key).unwrap();
            assert!(
                post_kill_lock.is_some(),
                "OS did not release key lock after hard kill at '{}'",
                stage
            );
            drop(post_kill_lock);

            let ns_dir = cache_dir.join(fs_sec::NAMESPACE_DIR_NAME);
            let usage_before_reclaim = inspect_usage(&cfg, false).unwrap();
            let post_kill_lookup = entry_lookup(&cfg, &key, &tool);

            match stage {
                "mid_tmp_write" => {
                    assert!(
                        marker_json["tmp_name"].as_str().unwrap_or("").ends_with(".part"),
                        "expected partial tmp artifact in marker: {}",
                        marker_text
                    );
                    assert!(
                        usage_before_reclaim.temp_bytes > 0,
                        "expected partial temp bytes visible before reclaim at mid_tmp_write"
                    );
                    assert_eq!(
                        post_kill_lookup.status,
                        LookupStatus::Miss,
                        "partial temp file must NEVER produce a cache Hit"
                    );
                }
                "after_payload_before_manifest" => {
                    assert_eq!(marker_json["payload_exists"], serde_json::json!(true));
                    assert_eq!(marker_json["manifest_exists"], serde_json::json!(false));
                    assert!(
                        usage_before_reclaim.orphan_bytes >= expected_payload.len() as u64,
                        "expected orphan payload bytes visible before reclaim"
                    );
                    assert_eq!(
                        post_kill_lookup.status,
                        LookupStatus::Miss,
                        "orphan payload without manifest must NEVER produce a cache Hit"
                    );
                }
                "after_manifest_before_cleanup" => {
                    assert_eq!(marker_json["payload_exists"], serde_json::json!(true));
                    assert_eq!(marker_json["manifest_exists"], serde_json::json!(true));
                    assert_eq!(marker_json["hint_exists"], serde_json::json!(true));
                    assert_eq!(
                        post_kill_lookup.status,
                        LookupStatus::Hit,
                        "committed manifest+payload must remain a valid Hit after post-commit crash"
                    );
                    assert_eq!(post_kill_lookup.payload_sha256, expected_sha);
                }
                _ => unreachable!(),
            }

            // Reclaim dead orphans/temps and verify clean subsequent commit & hit within budget!
            let usage_reclaimed = inspect_usage(&cfg, true).unwrap();
            assert_eq!(usage_reclaimed.orphan_bytes, 0);
            assert_eq!(usage_reclaimed.temp_bytes, 0);
            assert!(usage_reclaimed.total_managed_bytes <= cfg.max_total_bytes);
            assert_eq!(usage_reclaimed.total_managed_bytes, walk_real_disk_bytes(&ns_dir));

            let fresh_manifest = EntryManifest {
                format_version: CACHE_FORMAT_VERSION,
                synth_key_sha256: key.clone(),
                tool_key_sha256: tool.clone(),
                payload_bytes: expected_payload.len() as u64,
                payload_sha256: expected_sha.clone(),
                modules_elaborated: 1,
                blackbox_modules: 0,
                has_synthesizable_module: true,
                dependencies: vec![dep.clone()],
                negative_probes: vec![],
                created_unix_ms: 0,
                last_accessed_unix_ms: 0,
            };
            let recomputed = entry_commit(&cfg, fresh_manifest, &expected_payload);
            assert_eq!(recomputed.status, CommitStatus::Committed);
            let final_hit = entry_lookup(&cfg, &key, &tool);
            assert_eq!(final_hit.status, LookupStatus::Hit);
            assert_eq!(final_hit.payload_sha256, expected_sha);

            let final_usage = inspect_usage(&cfg, true).unwrap();
            assert_eq!(final_usage.orphan_bytes, 0);
            assert_eq!(final_usage.temp_bytes, 0);
            assert!(final_usage.total_managed_bytes <= cfg.max_total_bytes);
            assert_eq!(final_usage.total_managed_bytes, walk_real_disk_bytes(&ns_dir));

            records.push(serde_json::json!({
                "stage": stage,
                "killed_pid": child_pid,
                "sync_marker": marker_json,
                "pre_reclaim_orphan_bytes": usage_before_reclaim.orphan_bytes,
                "pre_reclaim_temp_bytes": usage_before_reclaim.temp_bytes,
                "post_kill_lookup_status": post_kill_lookup.status.as_str(),
                "post_reclaim_orphan_bytes": usage_reclaimed.orphan_bytes,
                "post_reclaim_temp_bytes": usage_reclaimed.temp_bytes,
                "post_recovery_commit_status": recomputed.status.as_str(),
                "post_recovery_lookup_status": final_hit.status.as_str(),
                "final_total_managed_bytes": final_usage.total_managed_bytes,
                "max_total_bytes": cfg.max_total_bytes,
            }));
        }

        if let Ok(ev_dir) = std::env::var("FPGA_M3AR03_EVIDENCE_DIR") {
            let p = PathBuf::from(ev_dir);
            let _ = fs::create_dir_all(&p);
            let _ = fs::write(
                p.join("m3_a_r03_three_point_crash_evidence.json"),
                serde_json::to_string_pretty(&serde_json::json!({
                    "platform": std::env::consts::OS,
                    "stages_verified": records.len(),
                    "records": records,
                }))
                .unwrap(),
            );
        }

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    #[ignore]
    fn m3_a_r03_race_worker() {
        let role = std::env::var("FPGA_M3AR03_ROLE").expect("ROLE");
        let worker_id = std::env::var("FPGA_M3AR03_WORKER_ID").expect("WORKER_ID");
        let cache_dir = PathBuf::from(std::env::var("FPGA_M3AR03_CACHE_DIR").expect("CACHE_DIR"));
        let barrier_dir = PathBuf::from(std::env::var("FPGA_M3AR03_BARRIER_DIR").expect("BARRIER_DIR"));
        let src_path = PathBuf::from(std::env::var("FPGA_M3AR03_SRC_PATH").expect("SRC_PATH"));
        let log_path = PathBuf::from(std::env::var("FPGA_M3AR03_LOG_PATH").expect("LOG_PATH"));
        let rounds: usize = std::env::var("FPGA_M3AR03_ROUNDS").unwrap().parse().unwrap();
        let max_total: u64 = std::env::var("FPGA_M3AR03_MAX_TOTAL").unwrap().parse().unwrap();
        let tool = std::env::var("FPGA_M3AR03_TOOL").expect("TOOL");

        let dep = snapshot_dependency(&src_path.to_string_lossy(), &src_path).unwrap();
        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.max_entry_bytes = 16 * 1024;
        cfg.max_total_bytes = max_total;
        cfg.lock_timeout_ms = 5_000;

        let keys: Vec<String> = (0..6)
            .map(|i| sha256_hex(format!("m3ar03_race_key_{}", i).as_bytes()))
            .collect();

        let mut log_lines = Vec::new();

        for r in 0..rounds {
            // Synchronize all 4 processes at the exact start of each round via parent barrier!
            let ready = barrier_dir.join(format!("r{:02}_ready_{}", r, worker_id));
            fs::write(&ready, "1").unwrap();
            let go = barrier_dir.join(format!("r{:02}_go", r));
            assert!(
                wait_for_file_exists(&go, 30_000),
                "worker {} timed out waiting for barrier round {}",
                worker_id,
                r
            );

            if role == "writer" {
                let w_idx: usize = worker_id.trim_start_matches('w').parse().unwrap_or(0);
                // Write 2 distinct keys per round with distinct version tags to force tight-budget eviction!
                for step in 0..2 {
                    let k_idx = (r * 2 + w_idx * 3 + step) % keys.len();
                    let key = &keys[k_idx];
                    let tag = format!("W{}_R{:02}_K{}_S{}", w_idx, r, k_idx, step);
                    let mut payload = format!("{{\"version\":\"{}\",\"pad\":\"", tag).into_bytes();
                    payload.resize(2600, b'A' + ((r + w_idx + step) % 26) as u8);
                    payload.extend_from_slice(b"\"}");
                    let p_sha = sha256_hex(&payload);

                    let lk = acquire_key_lock(&cfg, key).unwrap();
                    let (lock_acquired, lock_wait_ms, commit_status, evicted, total_bytes) =
                        if let Some(guard) = lk {
                            let lw = guard.wait_ms;
                            let manifest = EntryManifest {
                                format_version: CACHE_FORMAT_VERSION,
                                synth_key_sha256: key.clone(),
                                tool_key_sha256: tool.clone(),
                                payload_bytes: payload.len() as u64,
                                payload_sha256: p_sha.clone(),
                                modules_elaborated: 1,
                                blackbox_modules: 0,
                                has_synthesizable_module: true,
                                dependencies: vec![dep.clone()],
                                negative_probes: vec![],
                                created_unix_ms: 0,
                                last_accessed_unix_ms: 0,
                            };
                            let c = entry_commit(&cfg, manifest, &payload);
                            drop(guard);
                            (
                                true,
                                lw,
                                c.status.as_str().to_string(),
                                c.evicted_entries,
                                c.total_cache_bytes,
                            )
                        } else {
                            (false, 0.0, "key_lock_timeout".to_string(), 0, 0)
                        };

                    log_lines.push(
                        serde_json::json!({
                            "worker": worker_id,
                            "role": "writer",
                            "round": r,
                            "key_idx": k_idx,
                            "key": key,
                            "version": tag,
                            "payload_sha256": p_sha,
                            "lock_acquired": lock_acquired,
                            "lock_wait_ms": lock_wait_ms,
                            "status": commit_status,
                            "evicted_entries": evicted,
                            "total_cache_bytes": total_bytes,
                        })
                        .to_string(),
                    );
                }
            } else {
                // Reader scans all 6 keys overlapping with writers/evictors!
                for (k_idx, key) in keys.iter().enumerate() {
                    let lk = entry_lookup(&cfg, key, &tool);
                    let mut version_seen = String::new();
                    let mut payload_valid_json = false;
                    let mut sha_self_consistent = false;
                    if lk.status == LookupStatus::Hit {
                        sha_self_consistent = sha256_hex(&lk.payload) == lk.payload_sha256;
                        if let Ok(v) = serde_json::from_slice::<serde_json::Value>(&lk.payload) {
                            if let Some(vs) = v.get("version").and_then(|x| x.as_str()) {
                                version_seen = vs.to_string();
                                payload_valid_json = true;
                            }
                        }
                    }
                    log_lines.push(
                        serde_json::json!({
                            "worker": worker_id,
                            "role": "reader",
                            "round": r,
                            "key_idx": k_idx,
                            "key": key,
                            "status": lk.status.as_str(),
                            "reason": lk.reason,
                            "version_seen": version_seen,
                            "payload_sha256": lk.payload_sha256,
                            "payload_valid_json": payload_valid_json,
                            "sha_self_consistent": sha_self_consistent,
                        })
                        .to_string(),
                    );
                }
            }
        }

        fs::write(&log_path, log_lines.join("\n") + "\n").unwrap();
    }

    #[test]
    fn m3_a_r03_cross_process_read_write_evict_race() {
        let root = mk_temp_dir("m3a_r03_race");
        let cache_dir = root.join("cache");
        let barrier_dir = root.join("barrier");
        let logs_dir = root.join("logs");
        fs::create_dir_all(&barrier_dir).unwrap();
        fs::create_dir_all(&logs_dir).unwrap();

        let src = root.join("race_top.v");
        fs::write(&src, "module race_top; endmodule\n").unwrap();
        let tool = sha256_hex(b"r03_race_tool");
        let rounds = 12usize; // >= 10 rounds required by M3-A-R03
        // Each entry is ~3.3 KB; budget 10,500 B fits ~2 entries + metadata, guaranteeing heavy eviction!
        let max_total: u64 = 10_500;
        let exe = std::env::current_exe().expect("current_exe");

        let workers = [("writer", "w0"), ("writer", "w1"), ("reader", "r0"), ("reader", "r1")];
        let mut children = Vec::new();
        for (role, wid) in workers {
            let child = std::process::Command::new(&exe)
                .args(["--exact", "tests::m3_a_r03_race_worker", "--ignored", "--nocapture"])
                .env("FPGA_M3AR03_ROLE", role)
                .env("FPGA_M3AR03_WORKER_ID", wid)
                .env("FPGA_M3AR03_CACHE_DIR", &cache_dir)
                .env("FPGA_M3AR03_BARRIER_DIR", &barrier_dir)
                .env("FPGA_M3AR03_SRC_PATH", &src)
                .env("FPGA_M3AR03_LOG_PATH", logs_dir.join(format!("{}.jsonl", wid)))
                .env("FPGA_M3AR03_ROUNDS", rounds.to_string())
                .env("FPGA_M3AR03_MAX_TOTAL", max_total.to_string())
                .env("FPGA_M3AR03_TOOL", &tool)
                .spawn()
                .expect("spawn race worker");
            children.push((wid, child));
        }

        // Release each synchronized round barrier once all 4 OS processes arrive!
        for r in 0..rounds {
            for (_, wid) in workers {
                let ready = barrier_dir.join(format!("r{:02}_ready_{}", r, wid));
                assert!(
                    wait_for_file_exists(&ready, 30_000),
                    "worker {} failed to reach round {} barrier",
                    wid,
                    r
                );
            }
            fs::write(barrier_dir.join(format!("r{:02}_go", r)), "go").unwrap();
        }

        for (wid, mut child) in children {
            let st = child.wait().expect("wait race worker");
            assert!(st.success(), "race worker {} exited with failure: {:?}", wid, st);
        }

        // Collect all valid (key, version, sha256) written by writers, and verify every reader hit!
        let mut known_valid: HashMap<String, HashSet<(String, String)>> = HashMap::new();
        let mut total_commits = 0u64;
        let mut total_evictions = 0u64;
        let mut total_reads = 0u64;
        let mut total_hits = 0u64;
        let mut total_misses_or_contended = 0u64;
        let mut invalid_hits = 0u64;
        let mut round_summary: Vec<serde_json::Value> = Vec::new();

        for (_, wid) in workers {
            let text = fs::read_to_string(logs_dir.join(format!("{}.jsonl", wid))).unwrap();
            for line in text.lines().filter(|l| !l.trim().is_empty()) {
                let rec: serde_json::Value = serde_json::from_str(line).unwrap();
                if rec["role"] == "writer" {
                    let key = rec["key"].as_str().unwrap().to_string();
                    let ver = rec["version"].as_str().unwrap().to_string();
                    let sha = rec["payload_sha256"].as_str().unwrap().to_string();
                    known_valid.entry(key).or_default().insert((ver, sha));
                    if rec["status"] == "committed" {
                        total_commits += 1;
                    }
                    total_evictions += rec["evicted_entries"].as_u64().unwrap_or(0);
                }
            }
        }

        for (_, wid) in workers {
            let text = fs::read_to_string(logs_dir.join(format!("{}.jsonl", wid))).unwrap();
            for line in text.lines().filter(|l| !l.trim().is_empty()) {
                let rec: serde_json::Value = serde_json::from_str(line).unwrap();
                if rec["role"] == "reader" {
                    total_reads += 1;
                    if rec["status"] == "hit" {
                        total_hits += 1;
                        let key = rec["key"].as_str().unwrap();
                        let ver = rec["version_seen"].as_str().unwrap();
                        let sha = rec["payload_sha256"].as_str().unwrap();
                        let valid_json = rec["payload_valid_json"].as_bool().unwrap_or(false);
                        let self_ok = rec["sha_self_consistent"].as_bool().unwrap_or(false);
                        let known = known_valid
                            .get(key)
                            .map(|s| s.contains(&(ver.to_string(), sha.to_string())))
                            .unwrap_or(false);
                        if !valid_json || !self_ok || !known {
                            invalid_hits += 1;
                        }
                    } else {
                        total_misses_or_contended += 1;
                    }
                }
                round_summary.push(rec);
            }
        }

        assert_eq!(invalid_hits, 0, "reader observed corrupt or mismatched payload on Hit!");
        assert!(total_commits >= 20, "expected >=20 commits across 12 rounds, got {}", total_commits);
        assert!(total_evictions >= 10, "expected >=10 tight-budget evictions, got {}", total_evictions);
        assert!(total_reads == (rounds * 2 * 6) as u64);

        let mut cfg = CacheConfig::new(&cache_dir);
        cfg.max_total_bytes = max_total;
        let final_usage = inspect_usage(&cfg, true).unwrap();
        let ns_dir = cache_dir.join(fs_sec::NAMESPACE_DIR_NAME);
        let disk_bytes = walk_real_disk_bytes(&ns_dir);
        assert_eq!(final_usage.orphan_bytes, 0);
        assert_eq!(final_usage.temp_bytes, 0);
        assert!(
            final_usage.total_managed_bytes <= max_total,
            "final managed bytes {} > max_total {}",
            final_usage.total_managed_bytes,
            max_total
        );
        assert_eq!(final_usage.total_managed_bytes, disk_bytes);

        if let Ok(ev_dir) = std::env::var("FPGA_M3AR03_EVIDENCE_DIR") {
            let p = PathBuf::from(ev_dir);
            let _ = fs::create_dir_all(&p);
            let _ = fs::write(
                p.join("m3_a_r03_read_write_evict_race_evidence.json"),
                serde_json::to_string_pretty(&serde_json::json!({
                    "platform": std::env::consts::OS,
                    "rounds": rounds,
                    "workers": ["w0", "w1", "r0", "r1"],
                    "max_total_bytes": max_total,
                    "total_commits": total_commits,
                    "total_evictions": total_evictions,
                    "total_reads": total_reads,
                    "total_hits": total_hits,
                    "total_misses_or_contended": total_misses_or_contended,
                    "invalid_hits": invalid_hits,
                    "final_usage": final_usage,
                    "real_disk_bytes": disk_bytes,
                    "events": round_summary,
                }))
                .unwrap(),
            );
        }

        let _ = fs::remove_dir_all(&root);
    }
}
