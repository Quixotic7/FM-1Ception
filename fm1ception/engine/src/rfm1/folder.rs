//! The shared folder a Fantasy CFW reads samples from and keeps its files in (capability `fs1`,
//! the import module `rfm1_host_1`: the RemoteFM1 format's CAPABILITIES.md "Fantasy CFW").
//!
//! ```text
//! RemoteFM1/
//!   audio/        read by every cart            (/audio to the cart)
//!   code/<id>/    the cart's own, read-only     (/code)
//!   data/<id>/    the cart's own, read-write    (/data)
//! ```
//!
//! Requests return at once with an id; the host answers them between two calls into the module,
//! and the cart polls. Nothing is written into the module's memory during a call.

use std::collections::{BTreeMap, VecDeque};
use std::fs;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Component, Path, PathBuf};
use std::sync::Mutex;

pub const STAT: i32 = 1;
pub const LIST: i32 = 2;
pub const READ: i32 = 3;
pub const WRITE: i32 = 4;
pub const DELETE: i32 = 5;
pub const MKDIR: i32 = 6;

pub const PENDING: i32 = -1;
pub const ENOENT: i32 = -2;
pub const EACCES: i32 = -3;
pub const EIO: i32 = -4;
pub const ENOSPC: i32 = -5;
pub const EBUSY: i32 = -6;
pub const ECANCELED: i32 = -7;
pub const ENOFOLDER: i32 = -8;

/// At most this many requests in flight, each at most this long.
pub const MAX_IN_FLIGHT: usize = 32;
pub const MAX_LEN: i32 = 1 << 20;

static ROOT: Mutex<Option<PathBuf>> = Mutex::new(None);

/// Where the shared folder is (the user's choice); `None`: the default.
pub fn set_root(path: Option<PathBuf>) {
    *ROOT.lock().unwrap() = path;
}

/// The shared folder: the user's choice, or ~/Music/RemoteFM1 (Documents\RemoteFM1 on Windows), as
/// FM1VST keeps it, so the samples are where the other desktop host finds them.
pub fn root() -> PathBuf {
    if let Some(p) = ROOT.lock().unwrap().clone() {
        return p;
    }
    let home = std::env::var_os("HOME").or_else(|| std::env::var_os("USERPROFILE")).map(PathBuf::from).unwrap_or_default();
    if cfg!(windows) {
        home.join("Documents").join("RemoteFM1")
    } else {
        home.join("Music").join("RemoteFM1")
    }
}

struct Request {
    id: i32,
    op: i32,
    path: String,
    offset: i64,
    buf: u32,
    len: i32,
}

/// One cart's view of the folder: what its manifest lets it do, and its requests.
pub struct Folder {
    id: String,
    audio: (bool, bool),
    code: (bool, bool),
    data: (bool, bool),
    queue: VecDeque<Request>,
    done: BTreeMap<i32, i32>,
    next: i32,
    changed: i32,
}

impl Folder {
    pub fn new(manifest: &super::manifest::Manifest) -> Self {
        Folder {
            id: manifest.id.clone(),
            audio: manifest.access("audio"),
            code: manifest.access("code"),
            data: manifest.access("data"),
            queue: VecDeque::new(),
            done: BTreeMap::new(),
            next: 1,
            changed: 0,
        }
    }

    /// `fs_request`: queued, answered by [`Folder::serve`] after the call returns.
    pub fn request(&mut self, op: i32, path: String, offset: i64, buf: u32, len: i32) -> i32 {
        if !(STAT..=MKDIR).contains(&op) || !(0..=MAX_LEN).contains(&len) {
            return EIO;
        }
        if self.queue.len() + self.done.len() >= MAX_IN_FLIGHT {
            return EBUSY;
        }
        let id = self.next;
        self.next = if self.next >= i32::MAX - 1 { 1 } else { self.next + 1 };
        self.queue.push_back(Request { id, op, path, offset, buf, len });
        id
    }

    /// `fs_poll`: pending, or the result once (the id is then free).
    pub fn poll(&mut self, id: i32) -> i32 {
        if self.queue.iter().any(|r| r.id == id) {
            return PENDING;
        }
        self.done.remove(&id).unwrap_or(ENOENT)
    }

    /// `fs_cancel`: the host leaves the buffer alone; the poll says canceled.
    pub fn cancel(&mut self, id: i32) {
        if let Some(at) = self.queue.iter().position(|r| r.id == id) {
            self.queue.remove(at);
            self.done.insert(id, ECANCELED);
        } else if self.done.contains_key(&id) {
            self.done.insert(id, ECANCELED);
        }
    }

    pub fn changed(&self) -> i32 {
        self.changed
    }

    /// Answers the queued requests (between calls into the module), writing into its memory.
    pub fn serve(&mut self, mem: &mut [u8]) {
        while let Some(r) = self.queue.pop_front() {
            let result = self.answer(&r, mem);
            self.done.insert(r.id, result);
        }
    }

    fn answer(&self, r: &Request, mem: &mut [u8]) -> i32 {
        let (buf, len) = (r.buf as usize, r.len as usize);
        if buf.checked_add(len).map_or(true, |end| end > mem.len()) {
            return EIO;
        }
        let write = matches!(r.op, WRITE | DELETE | MKDIR);
        let path = match self.resolve(&r.path, write) {
            Ok(p) => p,
            Err(e) => return e,
        };
        let out = &mut mem[buf..buf + len];
        let result = match r.op {
            STAT => stat(&path, out),
            LIST => list(&path, r.offset, out),
            READ => read(&path, r.offset, out),
            WRITE => write_at(&path, r.offset, out),
            DELETE => delete(&path),
            _ => fs::create_dir(&path).or_else(|e| if path.is_dir() { Ok(()) } else { Err(e) }).map(|_| 0),
        };
        result.unwrap_or_else(|e| error(&e))
    }

    /// A cart's virtual path (`/audio/kick.wav`) as a path in the folder, if its manifest allows
    /// the access: no `..`, nothing outside the folder (symlinks included).
    fn resolve(&self, virt: &str, write: bool) -> Result<PathBuf, i32> {
        let rest = virt.strip_prefix('/').ok_or(ENOENT)?;
        let (top, rest) = rest.split_once('/').unwrap_or((rest, ""));
        let root = root();
        let (base, (r, w)) = match top {
            "audio" => (root.join("audio"), self.audio),
            "code" => (root.join("code").join(&self.id), self.code),
            "data" => (root.join("data").join(&self.id), self.data),
            _ => return Err(ENOENT),
        };
        if (write && !w) || (!write && !r) {
            return Err(EACCES);
        }
        // the folder and the cart's own parts of it, made on first use
        if !base.is_dir() {
            match top {
                "audio" | "data" => fs::create_dir_all(&base).map_err(|_| ENOFOLDER)?,
                _ => return Err(if root.is_dir() { ENOENT } else { ENOFOLDER }),
            }
        }
        let mut path = base.clone();
        for c in Path::new(rest).components() {
            match c {
                Component::Normal(part) => {
                    if part.to_string_lossy().starts_with('.') {
                        return Err(ENOENT);
                    }
                    path.push(part)
                }
                Component::CurDir => {}
                _ => return Err(EACCES),
            }
        }
        // a symlink out of the folder is refused
        let real_base = base.canonicalize().map_err(|_| ENOFOLDER)?;
        let mut probe = path.clone();
        while !probe.exists() {
            if !probe.pop() {
                break;
            }
        }
        if probe.exists() && !probe.canonicalize().map_err(|_| EIO)?.starts_with(&real_base) {
            return Err(EACCES);
        }
        Ok(path)
    }
}

fn error(e: &std::io::Error) -> i32 {
    match e.kind() {
        std::io::ErrorKind::NotFound => ENOENT,
        std::io::ErrorKind::PermissionDenied => EACCES,
        _ if e.raw_os_error() == Some(28) || e.raw_os_error() == Some(112) => ENOSPC,
        _ => EIO,
    }
}

/// A 16-byte record: size (u64), mtime (u32, seconds), is_dir (u32), little-endian.
fn stat(path: &Path, out: &mut [u8]) -> std::io::Result<i32> {
    if out.len() < 16 {
        return Ok(EIO);
    }
    let md = fs::metadata(path)?;
    let mtime = md.modified().ok().and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs());
    out[..8].copy_from_slice(&md.len().to_le_bytes());
    out[8..12].copy_from_slice(&(mtime.min(u32::MAX as u64) as u32).to_le_bytes());
    out[12..16].copy_from_slice(&(md.is_dir() as u32).to_le_bytes());
    Ok(16)
}

/// Entries `{u8 is_dir, u8 name_len, name}` from entry `offset` on, sorted by name, never split;
/// hidden files left out. Returns the entries written (0: the end).
fn list(path: &Path, offset: i64, out: &mut [u8]) -> std::io::Result<i32> {
    let mut names: Vec<(Vec<u8>, bool)> = fs::read_dir(path)?
        .filter_map(Result::ok)
        .filter_map(|e| {
            let name = e.file_name().to_string_lossy().into_owned();
            (!name.starts_with('.') && name.len() <= 255).then(|| (name.into_bytes(), e.path().is_dir()))
        })
        .collect();
    names.sort();
    let (mut at, mut n) = (0usize, 0i32);
    for (name, dir) in names.iter().skip(offset.max(0) as usize) {
        if at + 2 + name.len() > out.len() {
            break;
        }
        out[at] = *dir as u8;
        out[at + 1] = name.len() as u8;
        out[at + 2..at + 2 + name.len()].copy_from_slice(name);
        at += 2 + name.len();
        n += 1;
    }
    Ok(n)
}

fn read(path: &Path, offset: i64, out: &mut [u8]) -> std::io::Result<i32> {
    let mut f = fs::File::open(path)?;
    f.seek(SeekFrom::Start(offset.max(0) as u64))?;
    let mut got = 0;
    while got < out.len() {
        let n = f.read(&mut out[got..])?;
        if n == 0 {
            break;
        }
        got += n;
    }
    Ok(got as i32)
}

/// `offset` -1: the file is truncated and written from the start.
fn write_at(path: &Path, offset: i64, data: &[u8]) -> std::io::Result<i32> {
    let mut f = fs::OpenOptions::new().write(true).create(true).truncate(offset < 0).open(path)?;
    f.seek(SeekFrom::Start(offset.max(0) as u64))?;
    f.write_all(data)?;
    Ok(data.len() as i32)
}

fn delete(path: &Path) -> std::io::Result<i32> {
    if path.is_dir() {
        fs::remove_dir(path)?;
    } else {
        fs::remove_file(path)?;
    }
    Ok(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn serves_a_carts_folder_within_its_rights() {
        let dir = tempfile::tempdir().unwrap();
        set_root(Some(dir.path().to_path_buf()));
        fs::create_dir_all(dir.path().join("audio/kits")).unwrap();
        fs::write(dir.path().join("audio/kick.wav"), b"RIFFdata").unwrap();
        fs::write(dir.path().join("audio/.hidden"), b"x").unwrap();
        let manifest: super::super::manifest::Manifest =
            serde_json::from_str(r#"{"id":"cat","virtual":true,"needs":["fs1"],"folders":{"audio":"r","data":"rw"}}"#).unwrap();
        let mut f = Folder::new(&manifest);
        let mut mem = vec![0u8; 4096];

        let read = f.request(READ, "/audio/kick.wav".into(), 4, 100, 16);
        assert_eq!(f.poll(read), PENDING, "answered between calls, not at once");
        let list = f.request(LIST, "/audio".into(), 0, 200, 64);
        let write = f.request(WRITE, "/data/song.bin".into(), -1, 100, 4);
        let out = f.request(WRITE, "/audio/x.wav".into(), -1, 100, 4);
        let escape = f.request(READ, "/audio/../../etc/passwd".into(), 0, 100, 16);
        f.serve(&mut mem);
        assert_eq!(f.poll(read), 4);
        assert_eq!(&mem[100..104], b"data");
        assert_eq!(f.poll(list), 2, "kick.wav and kits, not the hidden file");
        assert_eq!(&mem[200..204], &[0, 8, b'k', b'i'], "sorted: kick.wav first");
        assert_eq!(f.poll(write), 4);
        assert_eq!(fs::read(dir.path().join("data/cat/song.bin")).unwrap(), b"data");
        assert_eq!(f.poll(out), EACCES, "audio is read-only");
        assert_eq!(f.poll(escape), EACCES, "no way out of the folder");
        assert_eq!(f.poll(read), ENOENT, "a result is given once");

        let ids: Vec<i32> = (0..MAX_IN_FLIGHT).map(|_| f.request(STAT, "/audio".into(), 0, 0, 16)).collect();
        assert!(ids.iter().all(|&id| id > 0));
        assert_eq!(f.request(STAT, "/audio".into(), 0, 0, 16), EBUSY);
        f.cancel(ids[0]);
        f.serve(&mut mem);
        assert_eq!(f.poll(ids[0]), ECANCELED);
        assert_eq!(f.poll(ids[1]), 16);
        set_root(None);
    }
}
