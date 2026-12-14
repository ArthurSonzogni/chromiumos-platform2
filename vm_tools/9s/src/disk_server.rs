// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Minimal read-only 9P2000.L single-file server exposing `/disk.img` backed by
//! a `DiskBackend`.

use std::cmp::min;
use std::collections::BTreeMap;
use std::io::{self, ErrorKind, Read, Write};

use crate::zstd_disk::DiskBackend;

// 9P2000.L message types from include/net/9p/9p.h.
const RLERROR: u8 = 7;
const TSTATFS: u8 = 8;
const RSTATFS: u8 = 9;
const TLOPEN: u8 = 12;
const RLOPEN: u8 = 13;
const TLCREATE: u8 = 14;
const TSYMLINK: u8 = 16;
const TMKNOD: u8 = 18;
const TRENAME: u8 = 20;
const TGETATTR: u8 = 24;
const RGETATTR: u8 = 25;
const TSETATTR: u8 = 26;
const TXATTRWALK: u8 = 30;
const TXATTRCREATE: u8 = 32;
const TREADDIR: u8 = 40;
const RREADDIR: u8 = 41;
const TFSYNC: u8 = 50;
const RFSYNC: u8 = 51;
const TLOCK: u8 = 52;
const TGETLOCK: u8 = 54;
const TLINK: u8 = 70;
const TMKDIR: u8 = 72;
const TRENAMEAT: u8 = 74;
const TUNLINKAT: u8 = 76;
const TVERSION: u8 = 100;
const RVERSION: u8 = 101;
const TATTACH: u8 = 104;
const RATTACH: u8 = 105;
const TFLUSH: u8 = 108;
const RFLUSH: u8 = 109;
const TWALK: u8 = 110;
const RWALK: u8 = 111;
const TREAD: u8 = 116;
const RREAD: u8 = 117;
const TWRITE: u8 = 118;
const TCLUNK: u8 = 120;
const RCLUNK: u8 = 121;
const TREMOVE: u8 = 122;

const P9_QTDIR: u8 = 0x80;
const P9_QTFILE: u8 = 0x00;

// 9P open flags from include/net/9p/9p.h.
const P9_WRONLY: u32 = 0o00000001;
const P9_RDWR: u32 = 0o00000002;
const P9_CREATE: u32 = 0o00000100;
const P9_TRUNC: u32 = 0o00001000;
const P9_APPEND: u32 = 0o00002000;
const P9_DIRECTORY: u32 = 0o00200000;

const P9_GETATTR_BASIC: u64 = 0x000007ff;

const MIN_MSIZE: u32 = 4096;
// Match Linux 9p trans=fd DEFAULT_MSIZE (128 KiB payload + 24-byte header).
const MAX_MSIZE: u32 = 128 * 1024 + 24;
const HEADER_SIZE: u32 = 7; // size (4) + type (1) + tag (2)
const READ_HEADER_SIZE: u32 = HEADER_SIZE + 4; // + count (4)
const MAX_FIDS: usize = 4096;

const DISK_FILE_NAME: &str = "disk.img";

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum Node {
    Root,
    Disk,
}

#[derive(Copy, Clone, Debug)]
struct FidState {
    node: Node,
    opened: bool,
}

fn qid_for(node: Node) -> [u8; 13] {
    let (ty, path): (u8, u64) = match node {
        Node::Root => (P9_QTDIR, 1),
        Node::Disk => (P9_QTFILE, 2),
    };
    let mut out = [0u8; 13];
    out[0] = ty;
    // version (bytes 1..5) stays 0
    out[5..13].copy_from_slice(&path.to_le_bytes());
    out
}

struct ReaderCursor<'a> {
    buf: &'a [u8],
    pos: usize,
}

impl<'a> ReaderCursor<'a> {
    fn new(buf: &'a [u8]) -> Self {
        Self { buf, pos: 0 }
    }

    fn take(&mut self, n: usize) -> io::Result<&'a [u8]> {
        let end = self
            .pos
            .checked_add(n)
            .filter(|&e| e <= self.buf.len())
            .ok_or_else(|| io::Error::from_raw_os_error(libc::EINVAL))?;
        let slice = &self.buf[self.pos..end];
        self.pos = end;
        Ok(slice)
    }

    fn read_u16(&mut self) -> io::Result<u16> {
        Ok(u16::from_le_bytes(self.take(2)?.try_into().unwrap()))
    }

    fn read_u32(&mut self) -> io::Result<u32> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }

    fn read_u64(&mut self) -> io::Result<u64> {
        Ok(u64::from_le_bytes(self.take(8)?.try_into().unwrap()))
    }

    fn read_str(&mut self) -> io::Result<&'a str> {
        let len = self.read_u16()? as usize;
        let bytes = self.take(len)?;
        std::str::from_utf8(bytes).map_err(|_| io::Error::from_raw_os_error(libc::EINVAL))
    }
}

fn push_str(out: &mut Vec<u8>, s: &str) {
    out.extend_from_slice(&(s.len() as u16).to_le_bytes());
    out.extend_from_slice(s.as_bytes());
}

fn push_dirent(out: &mut Vec<u8>, node: Node, next_offset: u64, dt_type: u8, name: &str) {
    out.extend_from_slice(&qid_for(node));
    out.extend_from_slice(&next_offset.to_le_bytes());
    out.push(dt_type);
    push_str(out, name);
}

fn errno_err(errno: i32) -> io::Error {
    io::Error::from_raw_os_error(errno)
}

pub struct SingleFile9pServer {
    backend: DiskBackend,
    msize: u32,
    fids: BTreeMap<u32, FidState>,
}

impl SingleFile9pServer {
    pub fn new(backend: DiskBackend) -> Self {
        Self {
            backend,
            msize: MAX_MSIZE,
            fids: BTreeMap::new(),
        }
    }

    pub fn serve_connection<R: Read, W: Write>(
        &mut self,
        reader: &mut R,
        writer: &mut W,
    ) -> io::Result<()> {
        let mut scratch = Vec::with_capacity(MAX_MSIZE as usize);
        loop {
            let mut size_buf = [0u8; 4];
            match reader.read_exact(&mut size_buf) {
                Ok(()) => {}
                Err(e) if e.kind() == ErrorKind::UnexpectedEof => return Ok(()),
                Err(e) => return Err(e),
            }

            let frame_size = u32::from_le_bytes(size_buf);
            if !(HEADER_SIZE..=MAX_MSIZE).contains(&frame_size) {
                return Err(io::Error::new(
                    ErrorKind::InvalidData,
                    format!("invalid 9P frame size: {}", frame_size),
                ));
            }

            let remaining = (frame_size - 4) as usize;
            scratch.resize(remaining, 0);
            reader.read_exact(&mut scratch)?;

            let msg_type = scratch[0];
            let tag = u16::from_le_bytes(scratch[1..3].try_into().unwrap());
            let body = &scratch[3..];

            let mut resp_body = Vec::new();
            let resp_type = match self.handle_request(msg_type, body, &mut resp_body) {
                Ok(ty) => ty,
                Err(e) => {
                    resp_body.clear();
                    let errno = e.raw_os_error().unwrap_or(libc::EIO) as u32;
                    resp_body.extend_from_slice(&errno.to_le_bytes());
                    RLERROR
                }
            };

            let total_size = HEADER_SIZE + resp_body.len() as u32;
            writer.write_all(&total_size.to_le_bytes())?;
            writer.write_all(&[resp_type])?;
            writer.write_all(&tag.to_le_bytes())?;
            writer.write_all(&resp_body)?;
            writer.flush()?;
        }
    }

    fn handle_request(&mut self, msg_type: u8, body: &[u8], resp: &mut Vec<u8>) -> io::Result<u8> {
        let mut r = ReaderCursor::new(body);
        match msg_type {
            TVERSION => {
                let req_msize = r.read_u32()?;
                let version = r.read_str()?;
                if req_msize < MIN_MSIZE {
                    return Err(errno_err(libc::EINVAL));
                }
                self.fids.clear();
                self.msize = min(req_msize, MAX_MSIZE);
                resp.extend_from_slice(&self.msize.to_le_bytes());
                if version == "9P2000.L" {
                    push_str(resp, "9P2000.L");
                } else {
                    push_str(resp, "unknown");
                }
                Ok(RVERSION)
            }
            TATTACH => {
                let fid = r.read_u32()?;
                let _afid = r.read_u32()?;
                let _uname = r.read_str()?;
                let _aname = r.read_str()?;
                let _n_uname = r.read_u32()?;
                if self.fids.contains_key(&fid) {
                    return Err(errno_err(libc::EBADF));
                }
                if self.fids.len() >= MAX_FIDS {
                    return Err(errno_err(libc::EMFILE));
                }
                self.fids.insert(
                    fid,
                    FidState {
                        node: Node::Root,
                        opened: false,
                    },
                );
                resp.extend_from_slice(&qid_for(Node::Root));
                Ok(RATTACH)
            }
            TWALK => {
                let fid = r.read_u32()?;
                let newfid = r.read_u32()?;
                let nwname = r.read_u16()? as usize;
                if nwname > 16 {
                    return Err(errno_err(libc::EINVAL));
                }
                if fid != newfid && self.fids.contains_key(&newfid) {
                    return Err(errno_err(libc::EBADF));
                }
                let mut cur_node = self
                    .fids
                    .get(&fid)
                    .ok_or_else(|| errno_err(libc::EBADF))?
                    .node;
                let mut wqids: Vec<[u8; 13]> = Vec::with_capacity(nwname);
                for _ in 0..nwname {
                    let name = r.read_str()?;
                    let next = match (cur_node, name) {
                        (_, ".") => Some(cur_node),
                        (_, "..") => Some(Node::Root),
                        (Node::Root, DISK_FILE_NAME) => Some(Node::Disk),
                        _ => None,
                    };
                    let Some(next_node) = next else {
                        break;
                    };
                    cur_node = next_node;
                    wqids.push(qid_for(cur_node));
                }
                if nwname > 0 && wqids.is_empty() {
                    return Err(errno_err(libc::ENOENT));
                }
                if wqids.len() == nwname {
                    if fid != newfid && self.fids.len() >= MAX_FIDS {
                        return Err(errno_err(libc::EMFILE));
                    }
                    self.fids.insert(
                        newfid,
                        FidState {
                            node: cur_node,
                            opened: false,
                        },
                    );
                }
                resp.extend_from_slice(&(wqids.len() as u16).to_le_bytes());
                for qid in &wqids {
                    resp.extend_from_slice(qid);
                }
                Ok(RWALK)
            }
            TLOPEN => {
                let fid_num = r.read_u32()?;
                let flags = r.read_u32()?;
                let fid = self
                    .fids
                    .get_mut(&fid_num)
                    .ok_or_else(|| errno_err(libc::EBADF))?;
                if (flags & (P9_WRONLY | P9_RDWR | P9_CREATE | P9_TRUNC | P9_APPEND)) != 0 {
                    return Err(errno_err(libc::EROFS));
                }
                if fid.node == Node::Disk && (flags & P9_DIRECTORY) != 0 {
                    return Err(errno_err(libc::ENOTDIR));
                }
                fid.opened = true;
                resp.extend_from_slice(&qid_for(fid.node));
                // iounit=0 tells Linux 9p to use client->msize - P9_IOHDRSZ.
                resp.extend_from_slice(&0u32.to_le_bytes());
                Ok(RLOPEN)
            }
            TGETATTR => {
                let fid_num = r.read_u32()?;
                let request_mask = r.read_u64()?;
                let fid = self
                    .fids
                    .get(&fid_num)
                    .ok_or_else(|| errno_err(libc::EBADF))?;
                let (mode, nlink, size, blocks) = match fid.node {
                    Node::Root => (libc::S_IFDIR | 0o555, 2u64, 0u64, 0u64),
                    Node::Disk => {
                        let sz = self.backend.len();
                        (libc::S_IFREG | 0o444, 1u64, sz, sz.div_ceil(512))
                    }
                };
                let valid = request_mask & P9_GETATTR_BASIC;
                resp.extend_from_slice(&valid.to_le_bytes());
                resp.extend_from_slice(&qid_for(fid.node));
                resp.extend_from_slice(&mode.to_le_bytes());
                resp.extend_from_slice(&0u32.to_le_bytes()); // uid
                resp.extend_from_slice(&0u32.to_le_bytes()); // gid
                resp.extend_from_slice(&nlink.to_le_bytes());
                resp.extend_from_slice(&0u64.to_le_bytes()); // rdev
                resp.extend_from_slice(&size.to_le_bytes());
                resp.extend_from_slice(&4096u64.to_le_bytes()); // blksize
                resp.extend_from_slice(&blocks.to_le_bytes());
                // atime/mtime/ctime/btime/gen/data_version (10 x u64)
                resp.resize(resp.len() + 10 * 8, 0);
                Ok(RGETATTR)
            }
            TREAD => {
                let fid_num = r.read_u32()?;
                let offset = r.read_u64()?;
                let req_count = r.read_u32()?;
                let fid = self
                    .fids
                    .get(&fid_num)
                    .ok_or_else(|| errno_err(libc::EBADF))?;
                if !fid.opened {
                    return Err(errno_err(libc::EBADF));
                }
                if fid.node == Node::Root {
                    return Err(errno_err(libc::EISDIR));
                }
                let max_payload = self.msize.saturating_sub(READ_HEADER_SIZE);
                let count = min(req_count, max_payload) as usize;
                let count_pos = resp.len();
                resp.extend_from_slice(&0u32.to_le_bytes());
                let data_start = resp.len();
                resp.resize(data_start + count, 0);
                let n = self.backend.read_at(offset, &mut resp[data_start..])?;
                resp.truncate(data_start + n);
                resp[count_pos..count_pos + 4].copy_from_slice(&(n as u32).to_le_bytes());
                Ok(RREAD)
            }
            TREADDIR => {
                let fid_num = r.read_u32()?;
                let offset = r.read_u64()?;
                let req_count = r.read_u32()?;
                let fid = self
                    .fids
                    .get(&fid_num)
                    .ok_or_else(|| errno_err(libc::EBADF))?;
                if !fid.opened {
                    return Err(errno_err(libc::EBADF));
                }
                if fid.node != Node::Root {
                    return Err(errno_err(libc::ENOTDIR));
                }
                let max_payload =
                    min(req_count, self.msize.saturating_sub(READ_HEADER_SIZE)) as usize;
                let mut entries_buf = Vec::new();
                let items = [
                    (0u64, Node::Root, 1u64, libc::DT_DIR, "."),
                    (1u64, Node::Root, 2u64, libc::DT_DIR, ".."),
                    (2u64, Node::Disk, 3u64, libc::DT_REG, DISK_FILE_NAME),
                ];
                let mut tmp = Vec::new();
                for &(idx, node, next_off, dt, name) in &items {
                    if idx < offset {
                        continue;
                    }
                    tmp.clear();
                    push_dirent(&mut tmp, node, next_off, dt, name);
                    if entries_buf.len() + tmp.len() > max_payload {
                        break;
                    }
                    entries_buf.extend_from_slice(&tmp);
                }
                resp.extend_from_slice(&(entries_buf.len() as u32).to_le_bytes());
                resp.extend_from_slice(&entries_buf);
                Ok(RREADDIR)
            }
            TSTATFS => {
                let fid_num = r.read_u32()?;
                if !self.fids.contains_key(&fid_num) {
                    return Err(errno_err(libc::EBADF));
                }
                let blocks = self.backend.len().div_ceil(4096);
                resp.extend_from_slice(&0x01021997u32.to_le_bytes()); // V9FS_MAGIC
                resp.extend_from_slice(&4096u32.to_le_bytes()); // bsize
                resp.extend_from_slice(&blocks.to_le_bytes()); // blocks
                resp.extend_from_slice(&0u64.to_le_bytes()); // bfree
                resp.extend_from_slice(&0u64.to_le_bytes()); // bavail
                resp.extend_from_slice(&2u64.to_le_bytes()); // files
                resp.extend_from_slice(&0u64.to_le_bytes()); // ffree
                resp.extend_from_slice(&0u64.to_le_bytes()); // fsid
                resp.extend_from_slice(&255u32.to_le_bytes()); // namelen
                Ok(RSTATFS)
            }
            TFLUSH => {
                let _oldtag = r.read_u16()?;
                Ok(RFLUSH)
            }
            TFSYNC => {
                let fid_num = r.read_u32()?;
                let _datasync = r.read_u32()?;
                if !self.fids.contains_key(&fid_num) {
                    return Err(errno_err(libc::EBADF));
                }
                Ok(RFSYNC)
            }
            TCLUNK => {
                let fid_num = r.read_u32()?;
                if self.fids.remove(&fid_num).is_none() {
                    return Err(errno_err(libc::EBADF));
                }
                Ok(RCLUNK)
            }
            TXATTRWALK | TLOCK | TGETLOCK => Err(errno_err(libc::EOPNOTSUPP)),
            TWRITE | TLCREATE | TSYMLINK | TMKNOD | TRENAME | TSETATTR | TXATTRCREATE | TLINK
            | TMKDIR | TRENAMEAT | TUNLINKAT | TREMOVE => Err(errno_err(libc::EROFS)),
            _ => Err(errno_err(libc::EOPNOTSUPP)),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    fn build_tframe(msg_type: u8, tag: u16, body: &[u8]) -> Vec<u8> {
        let total = HEADER_SIZE + body.len() as u32;
        let mut frame = Vec::with_capacity(total as usize);
        frame.extend_from_slice(&total.to_le_bytes());
        frame.push(msg_type);
        frame.extend_from_slice(&tag.to_le_bytes());
        frame.extend_from_slice(body);
        frame
    }

    fn parse_rframe(buf: &mut Cursor<Vec<u8>>) -> (u8, u16, Vec<u8>) {
        let mut hdr = [0u8; 7];
        buf.read_exact(&mut hdr).unwrap();
        let total = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
        let ty = hdr[4];
        let tag = u16::from_le_bytes(hdr[5..7].try_into().unwrap());
        let mut body = vec![0u8; (total - HEADER_SIZE) as usize];
        buf.read_exact(&mut body).unwrap();
        (ty, tag, body)
    }

    fn make_raw_btrfs_backend(payload_marker: &[u8]) -> DiskBackend {
        use std::sync::atomic::{AtomicU64, Ordering};
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let path = std::env::temp_dir().join(format!(
            "9s_srv_test_{}_{}.img",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let mut f = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .open(&path)
            .unwrap();
        std::fs::remove_file(&path).unwrap();

        let mut data = vec![0u8; 0x11000];
        data[0x10040..0x10048].copy_from_slice(b"_BHRfS_M");
        data[0x10500..0x10500 + payload_marker.len()].copy_from_slice(payload_marker);
        f.write_all(&data).unwrap();
        f.flush().unwrap();
        DiskBackend::from_file(f).unwrap()
    }

    #[test]
    fn session_read_readdir_and_ro_guards() {
        let backend = make_raw_btrfs_backend(b"HELLO_BTRFS");
        let expected_size = backend.len();
        let mut srv = SingleFile9pServer::new(backend);

        let mut reqs = Vec::new();
        // 1. Tversion
        let mut b = Vec::new();
        b.extend_from_slice(&MAX_MSIZE.to_le_bytes());
        push_str(&mut b, "9P2000.L");
        reqs.extend(build_tframe(TVERSION, 1, &b));

        // 2. Tattach fid=1
        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        b.extend_from_slice(&u32::MAX.to_le_bytes());
        push_str(&mut b, "root");
        push_str(&mut b, "");
        b.extend_from_slice(&0u32.to_le_bytes());
        reqs.extend(build_tframe(TATTACH, 2, &b));

        // 3. Twalk fid=1 newfid=2 ["missing"] -> ENOENT
        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&1u16.to_le_bytes());
        push_str(&mut b, "missing");
        reqs.extend(build_tframe(TWALK, 3, &b));

        // 4. Twalk fid=1 newfid=2 ["disk.img"]
        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&1u16.to_le_bytes());
        push_str(&mut b, "disk.img");
        reqs.extend(build_tframe(TWALK, 4, &b));

        // 5. Tgetattr fid=2
        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&P9_GETATTR_BASIC.to_le_bytes());
        reqs.extend(build_tframe(TGETATTR, 5, &b));

        // 6. Tlopen fid=2 O_RDWR -> EROFS
        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&P9_RDWR.to_le_bytes());
        reqs.extend(build_tframe(TLOPEN, 6, &b));

        // 7. Tlopen fid=2 O_RDONLY
        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&0u32.to_le_bytes());
        reqs.extend(build_tframe(TLOPEN, 7, &b));

        // 8. Tread fid=2 offset=0x10500 count=11
        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&0x10500u64.to_le_bytes());
        b.extend_from_slice(&11u32.to_le_bytes());
        reqs.extend(build_tframe(TREAD, 8, &b));

        // 9. Twrite fid=2 -> EROFS
        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&0u64.to_le_bytes());
        b.extend_from_slice(&1u32.to_le_bytes());
        b.push(0);
        reqs.extend(build_tframe(TWRITE, 9, &b));

        // 10. Tlopen fid=1 & Treaddir fid=1
        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        b.extend_from_slice(&P9_DIRECTORY.to_le_bytes());
        reqs.extend(build_tframe(TLOPEN, 10, &b));

        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        b.extend_from_slice(&0u64.to_le_bytes());
        b.extend_from_slice(&4096u32.to_le_bytes());
        reqs.extend(build_tframe(TREADDIR, 11, &b));

        // 11. Txattrwalk -> EOPNOTSUPP, Tstatfs -> RSTATFS, Tclunk(2)
        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&3u32.to_le_bytes());
        push_str(&mut b, "user.test");
        reqs.extend(build_tframe(TXATTRWALK, 12, &b));

        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        reqs.extend(build_tframe(TSTATFS, 13, &b));

        b.clear();
        b.extend_from_slice(&2u32.to_le_bytes());
        reqs.extend(build_tframe(TCLUNK, 14, &b));

        let mut reader = Cursor::new(reqs);
        let mut resp_bytes = Vec::new();
        srv.serve_connection(&mut reader, &mut resp_bytes).unwrap();

        let mut out = Cursor::new(resp_bytes);

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RVERSION, 1));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            MAX_MSIZE
        );

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RATTACH, 2));

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLERROR, 3));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            libc::ENOENT as u32
        );

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RWALK, 4));
        assert_eq!(u16::from_le_bytes(body[0..2].try_into().unwrap()), 1);

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RGETATTR, 5));
        // size field in Rgetattr sits at offset
        // 8(valid)+13(qid)+4(mode)+4(uid)+4(gid)+8(nlink)+8(rdev) = 49.
        assert_eq!(
            u64::from_le_bytes(body[49..57].try_into().unwrap()),
            expected_size
        );

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLERROR, 6));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            libc::EROFS as u32
        );

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLOPEN, 7));

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RREAD, 8));
        assert_eq!(u32::from_le_bytes(body[0..4].try_into().unwrap()), 11);
        assert_eq!(&body[4..], b"HELLO_BTRFS");

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLERROR, 9));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            libc::EROFS as u32
        );

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLOPEN, 10));

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RREADDIR, 11));
        assert!(body.len() > 4);

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLERROR, 12));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            libc::EOPNOTSUPP as u32
        );

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RSTATFS, 13));

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RCLUNK, 14));
    }

    #[test]
    fn fid_table_is_capped_at_max_fids() {
        let backend = make_raw_btrfs_backend(b"HELLO_BTRFS");
        let mut srv = SingleFile9pServer::new(backend);

        let mut reqs = Vec::new();
        let mut b = Vec::new();
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&u32::MAX.to_le_bytes());
        push_str(&mut b, "root");
        push_str(&mut b, "");
        b.extend_from_slice(&0u32.to_le_bytes());
        reqs.extend(build_tframe(TATTACH, 1, &b));

        for fid in 1..(MAX_FIDS as u32) {
            b.clear();
            b.extend_from_slice(&0u32.to_le_bytes());
            b.extend_from_slice(&fid.to_le_bytes());
            b.extend_from_slice(&0u16.to_le_bytes());
            reqs.extend(build_tframe(TWALK, 2, &b));
        }

        // TWALK with fid != newfid at capacity fails with EMFILE.
        b.clear();
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&(MAX_FIDS as u32).to_le_bytes());
        b.extend_from_slice(&0u16.to_le_bytes());
        reqs.extend(build_tframe(TWALK, 3, &b));

        // TATTACH at capacity fails with EMFILE.
        b.clear();
        b.extend_from_slice(&(MAX_FIDS as u32).to_le_bytes());
        b.extend_from_slice(&u32::MAX.to_le_bytes());
        push_str(&mut b, "root");
        push_str(&mut b, "");
        b.extend_from_slice(&0u32.to_le_bytes());
        reqs.extend(build_tframe(TATTACH, 4, &b));

        // TWALK in-place (fid == newfid) at capacity succeeds.
        b.clear();
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&0u16.to_le_bytes());
        reqs.extend(build_tframe(TWALK, 5, &b));

        // TCLUNK frees a slot so a subsequent TWALK succeeds.
        b.clear();
        b.extend_from_slice(&1u32.to_le_bytes());
        reqs.extend(build_tframe(TCLUNK, 6, &b));

        b.clear();
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&(MAX_FIDS as u32).to_le_bytes());
        b.extend_from_slice(&0u16.to_le_bytes());
        reqs.extend(build_tframe(TWALK, 7, &b));

        let mut reader = Cursor::new(reqs);
        let mut resp_bytes = Vec::new();
        srv.serve_connection(&mut reader, &mut resp_bytes).unwrap();

        let mut out = Cursor::new(resp_bytes);
        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RATTACH, 1));
        for _ in 1..MAX_FIDS {
            let (ty, tag, _) = parse_rframe(&mut out);
            assert_eq!((ty, tag), (RWALK, 2));
        }

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLERROR, 3));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            libc::EMFILE as u32
        );

        let (ty, tag, body) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RLERROR, 4));
        assert_eq!(
            u32::from_le_bytes(body[0..4].try_into().unwrap()),
            libc::EMFILE as u32
        );

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RWALK, 5));

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RCLUNK, 6));

        let (ty, tag, _) = parse_rframe(&mut out);
        assert_eq!((ty, tag), (RWALK, 7));
    }
}
