// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Read-only random-access backend for seekable zstd archives and raw btrfs
//! disk images.

use std::cmp::min;
use std::collections::VecDeque;
use std::fs::File;
use std::io::{self, ErrorKind};
use std::os::unix::fs::FileExt;

const ZSTD_SKIPPABLE_SEEK_TABLE_MAGIC: u32 = 0x184D2A5E;
const ZSTD_SEEK_TABLE_FOOTER_MAGIC: u32 = 0x8F92EAB1;
const ZSTD_SEEK_TABLE_FOOTER_SIZE: u64 = 9;
const ZSTD_SKIPPABLE_HEADER_SIZE: u64 = 8;

const BTRFS_MAGIC: &[u8; 8] = b"_BHRfS_M";
const BTRFS_MAGIC_OFFSET: u64 = 0x10040;

// Guardrails against crafted seek tables allocating unbounded host memory.
const MAX_SEEK_TABLE_BYTES: u64 = 64 * 1024 * 1024;
const MAX_FRAME_SIZE: u64 = 16 * 1024 * 1024;
const FRAME_CACHE_CAPACITY: usize = 16;

fn invalid_data(msg: impl Into<String>) -> io::Error {
    io::Error::new(ErrorKind::InvalidData, msg.into())
}

#[derive(Debug)]
struct ZstdSeekTable {
    cumulative_compressed: Vec<u64>,
    cumulative_decompressed: Vec<u64>,
}

impl ZstdSeekTable {
    fn from_bytes(
        entries: &[u8],
        num_frames: usize,
        checksum_flag: bool,
        max_compressed_end: u64,
    ) -> io::Result<Self> {
        let entry_size = if checksum_flag { 12 } else { 8 };
        if entries.len() != num_frames * entry_size {
            return Err(invalid_data("seek table size mismatch"));
        }

        let mut cumulative_compressed = Vec::with_capacity(num_frames + 1);
        let mut cumulative_decompressed = Vec::with_capacity(num_frames + 1);
        cumulative_compressed.push(0);
        cumulative_decompressed.push(0);

        let mut total_compressed: u64 = 0;
        let mut total_decompressed: u64 = 0;

        for chunk in entries.chunks_exact(entry_size) {
            let compressed_size = u32::from_le_bytes(chunk[0..4].try_into().unwrap()) as u64;
            let decompressed_size = u32::from_le_bytes(chunk[4..8].try_into().unwrap()) as u64;

            if compressed_size > MAX_FRAME_SIZE || decompressed_size > MAX_FRAME_SIZE {
                return Err(invalid_data("seek table frame exceeds size limit"));
            }

            total_compressed = total_compressed
                .checked_add(compressed_size)
                .ok_or_else(|| invalid_data("compressed size overflow"))?;
            total_decompressed = total_decompressed
                .checked_add(decompressed_size)
                .ok_or_else(|| invalid_data("decompressed size overflow"))?;

            if total_compressed > max_compressed_end {
                return Err(invalid_data(
                    "seek table compressed offsets exceed file size",
                ));
            }

            cumulative_compressed.push(total_compressed);
            cumulative_decompressed.push(total_decompressed);
        }

        if total_decompressed == 0 {
            return Err(invalid_data("seekable zstd archive is empty"));
        }

        Ok(Self {
            cumulative_compressed,
            cumulative_decompressed,
        })
    }

    fn total_decompressed_size(&self) -> u64 {
        *self.cumulative_decompressed.last().unwrap_or(&0)
    }

    /// Returns the index of the frame containing `decompressed_offset`.
    /// Zero-decompressed-size skippable frames produce identical adjacent
    /// cumulative offsets and are skipped by `partition_point`.
    fn find_frame_index(&self, decompressed_offset: u64) -> Option<usize> {
        if decompressed_offset >= self.total_decompressed_size() {
            return None;
        }
        self.cumulative_decompressed
            .partition_point(|&size| size <= decompressed_offset)
            .checked_sub(1)
    }
}

pub struct ZstdDisk {
    file: File,
    seek_table: ZstdSeekTable,
    decompressor: zstd::bulk::Decompressor<'static>,
    cache: VecDeque<(usize, Vec<u8>)>,
}

impl ZstdDisk {
    pub fn from_file(file: File) -> io::Result<Self> {
        let file_len = file.metadata()?.len();
        let min_len = ZSTD_SKIPPABLE_HEADER_SIZE + ZSTD_SEEK_TABLE_FOOTER_SIZE;
        if file_len < min_len {
            return Err(invalid_data("file too small to contain zstd seek table"));
        }

        let mut footer = [0u8; ZSTD_SEEK_TABLE_FOOTER_SIZE as usize];
        file.read_exact_at(&mut footer, file_len - ZSTD_SEEK_TABLE_FOOTER_SIZE)?;

        let footer_magic = u32::from_le_bytes(footer[5..9].try_into().unwrap());
        if footer_magic != ZSTD_SEEK_TABLE_FOOTER_MAGIC {
            return Err(invalid_data("missing zstd seek table footer magic"));
        }

        let num_frames = u32::from_le_bytes(footer[0..4].try_into().unwrap()) as u64;
        let descriptor = footer[4];
        if (descriptor & 0x7C) != 0 {
            return Err(invalid_data(
                "unsupported reserved flags in zstd seek table footer",
            ));
        }
        let checksum_flag = (descriptor & 0x80) != 0;
        let entry_size = if checksum_flag { 12u64 } else { 8u64 };

        let entries_size = num_frames
            .checked_mul(entry_size)
            .ok_or_else(|| invalid_data("seek table byte size overflow"))?;
        if entries_size > MAX_SEEK_TABLE_BYTES {
            return Err(invalid_data("seek table exceeds maximum supported size"));
        }

        let total_seek_frame_size = ZSTD_SKIPPABLE_HEADER_SIZE
            .checked_add(entries_size)
            .and_then(|v| v.checked_add(ZSTD_SEEK_TABLE_FOOTER_SIZE))
            .ok_or_else(|| invalid_data("seek frame size overflow"))?;
        if total_seek_frame_size > file_len {
            return Err(invalid_data("seek table larger than file"));
        }

        let seek_frame_offset = file_len - total_seek_frame_size;
        let mut header = [0u8; ZSTD_SKIPPABLE_HEADER_SIZE as usize];
        file.read_exact_at(&mut header, seek_frame_offset)?;

        let frame_magic = u32::from_le_bytes(header[0..4].try_into().unwrap());
        let frame_payload_size = u32::from_le_bytes(header[4..8].try_into().unwrap()) as u64;
        if frame_magic != ZSTD_SKIPPABLE_SEEK_TABLE_MAGIC
            || frame_payload_size != entries_size + ZSTD_SEEK_TABLE_FOOTER_SIZE
        {
            return Err(invalid_data(
                "invalid zstd seek table skippable frame header",
            ));
        }

        let mut entries = vec![0u8; entries_size as usize];
        file.read_exact_at(&mut entries, seek_frame_offset + ZSTD_SKIPPABLE_HEADER_SIZE)?;

        let seek_table = ZstdSeekTable::from_bytes(
            &entries,
            num_frames as usize,
            checksum_flag,
            seek_frame_offset,
        )?;
        let decompressor = zstd::bulk::Decompressor::new()?;

        Ok(Self {
            file,
            seek_table,
            decompressor,
            cache: VecDeque::with_capacity(FRAME_CACHE_CAPACITY),
        })
    }

    pub fn len(&self) -> u64 {
        self.seek_table.total_decompressed_size()
    }

    fn get_or_decompress_frame(&mut self, frame_index: usize) -> io::Result<&[u8]> {
        if let Some(pos) = self.cache.iter().position(|(idx, _)| *idx == frame_index) {
            if pos != 0 {
                let entry = self.cache.remove(pos).unwrap();
                self.cache.push_front(entry);
            }
            return Ok(&self.cache.front().unwrap().1);
        }

        let compressed_start = self.seek_table.cumulative_compressed[frame_index];
        let compressed_end = self.seek_table.cumulative_compressed[frame_index + 1];
        let compressed_len = (compressed_end - compressed_start) as usize;

        let decompressed_start = self.seek_table.cumulative_decompressed[frame_index];
        let decompressed_end = self.seek_table.cumulative_decompressed[frame_index + 1];
        let expected_decompressed_len = (decompressed_end - decompressed_start) as usize;

        if expected_decompressed_len == 0 {
            return Err(invalid_data("unexpected empty decompressed frame"));
        }

        let mut compressed = vec![0u8; compressed_len];
        self.file.read_exact_at(&mut compressed, compressed_start)?;

        let mut decompressed = Vec::with_capacity(expected_decompressed_len);
        let actual_len = self
            .decompressor
            .decompress_to_buffer(&compressed, &mut decompressed)?;
        if actual_len != expected_decompressed_len {
            return Err(invalid_data(format!(
                "decompressed frame length mismatch: got {}, expected {}",
                actual_len, expected_decompressed_len
            )));
        }

        if self.cache.len() == FRAME_CACHE_CAPACITY {
            self.cache.pop_back();
        }
        self.cache.push_front((frame_index, decompressed));
        Ok(&self.cache.front().unwrap().1)
    }

    pub fn read_at(&mut self, mut offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        let total = self.len();
        if offset >= total || buf.is_empty() {
            return Ok(0);
        }

        let mut total_read = 0usize;
        while total_read < buf.len() && offset < total {
            let frame_index = self
                .seek_table
                .find_frame_index(offset)
                .ok_or_else(|| invalid_data(format!("no frame covers offset {}", offset)))?;
            let frame_start = self.seek_table.cumulative_decompressed[frame_index];
            let in_frame_offset = (offset - frame_start) as usize;

            let frame_data = self.get_or_decompress_frame(frame_index)?;
            let available = frame_data
                .len()
                .checked_sub(in_frame_offset)
                .ok_or_else(|| invalid_data("frame offset past decompressed data"))?;
            let to_copy = min(buf.len() - total_read, available);
            buf[total_read..total_read + to_copy]
                .copy_from_slice(&frame_data[in_frame_offset..in_frame_offset + to_copy]);

            total_read += to_copy;
            offset += to_copy as u64;
        }

        Ok(total_read)
    }
}

pub enum DiskBackend {
    SeekableZstd(ZstdDisk),
    Raw { file: File, size: u64 },
}

fn is_raw_btrfs(file: &File, file_len: u64) -> io::Result<bool> {
    if file_len < BTRFS_MAGIC_OFFSET + BTRFS_MAGIC.len() as u64 {
        return Ok(false);
    }
    let mut magic = [0u8; 8];
    file.read_exact_at(&mut magic, BTRFS_MAGIC_OFFSET)?;
    Ok(&magic == BTRFS_MAGIC)
}

impl DiskBackend {
    pub fn from_file(file: File) -> io::Result<Self> {
        let file_for_raw = file.try_clone()?;
        match ZstdDisk::from_file(file) {
            Ok(zstd_disk) => Ok(DiskBackend::SeekableZstd(zstd_disk)),
            Err(zstd_err) => {
                let size = file_for_raw.metadata()?.len();
                if is_raw_btrfs(&file_for_raw, size)? {
                    return Ok(DiskBackend::Raw {
                        file: file_for_raw,
                        size,
                    });
                }
                Err(invalid_data(format!(
                    "file is neither a valid seekable zstd archive ({}) nor a raw btrfs image",
                    zstd_err
                )))
            }
        }
    }

    pub fn len(&self) -> u64 {
        match self {
            DiskBackend::SeekableZstd(d) => d.len(),
            DiskBackend::Raw { size, .. } => *size,
        }
    }

    pub fn read_at(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        match self {
            DiskBackend::SeekableZstd(d) => d.read_at(offset, buf),
            DiskBackend::Raw { file, size } => {
                if offset >= *size || buf.is_empty() {
                    return Ok(0);
                }
                let max_read = min(buf.len() as u64, *size - offset) as usize;
                let mut total = 0;
                while total < max_read {
                    let n = file.read_at(&mut buf[total..max_read], offset + total as u64)?;
                    if n == 0 {
                        break;
                    }
                    total += n;
                }
                Ok(total)
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Seek, SeekFrom, Write};

    fn build_seekable_zstd_image(
        chunks: &[&[u8]],
        with_metadata_skippable: bool,
        with_checksums: bool,
    ) -> Vec<u8> {
        let mut out = Vec::new();
        let mut entries: Vec<(u32, u32)> = Vec::new();

        for chunk in chunks {
            let compressed = zstd::bulk::compress(chunk, 0).expect("compress failed");
            entries.push((compressed.len() as u32, chunk.len() as u32));
            out.extend_from_slice(&compressed);
        }

        if with_metadata_skippable {
            let meta_payload = b"CROSVMEXPMETA\x00user.crostini.vm_type\x001\x00";
            out.extend_from_slice(&0x184D2A55u32.to_le_bytes());
            out.extend_from_slice(&(meta_payload.len() as u32).to_le_bytes());
            out.extend_from_slice(meta_payload);
            entries.push(((8 + meta_payload.len()) as u32, 0));
        }

        let entry_size = if with_checksums { 12 } else { 8 };
        let payload_len = entries.len() as u32 * entry_size + 9;
        out.extend_from_slice(&ZSTD_SKIPPABLE_SEEK_TABLE_MAGIC.to_le_bytes());
        out.extend_from_slice(&payload_len.to_le_bytes());
        for (csize, dsize) in &entries {
            out.extend_from_slice(&csize.to_le_bytes());
            out.extend_from_slice(&dsize.to_le_bytes());
            if with_checksums {
                out.extend_from_slice(&0x12345678u32.to_le_bytes());
            }
        }
        out.extend_from_slice(&(entries.len() as u32).to_le_bytes());
        out.push(if with_checksums { 0x80 } else { 0x00 });
        out.extend_from_slice(&ZSTD_SEEK_TABLE_FOOTER_MAGIC.to_le_bytes());
        out
    }

    fn write_temp_file(bytes: &[u8]) -> File {
        let mut file = tempfile_impl();
        file.write_all(bytes).unwrap();
        file.flush().unwrap();
        file.seek(SeekFrom::Start(0)).unwrap();
        file
    }

    fn tempfile_impl() -> File {
        // Use O_TMPFILE-free POSIX temp file under /tmp for host & dut test runs.
        use std::sync::atomic::{AtomicU64, Ordering};
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let id = COUNTER.fetch_add(1, Ordering::Relaxed);
        let path =
            std::env::temp_dir().join(format!("9s_zstd_test_{}_{}.bin", std::process::id(), id));
        let file = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .open(&path)
            .unwrap();
        std::fs::remove_file(&path).unwrap();
        file
    }

    #[test]
    fn seekable_zstd_multi_frame_and_metadata_skippable() {
        let mut c0 = vec![0u8; 4096];
        let mut c1 = vec![0u8; 4096];
        let mut c2 = vec![0u8; 1024];
        for (i, b) in c0.iter_mut().enumerate() {
            *b = (i % 251) as u8;
        }
        for (i, b) in c1.iter_mut().enumerate() {
            *b = ((i * 7 + 3) % 251) as u8;
        }
        for (i, b) in c2.iter_mut().enumerate() {
            *b = ((i * 13 + 5) % 251) as u8;
        }

        let mut expected = Vec::new();
        expected.extend_from_slice(&c0);
        expected.extend_from_slice(&c1);
        expected.extend_from_slice(&c2);

        let image = build_seekable_zstd_image(&[&c0, &c1, &c2], true, false);
        let file = write_temp_file(&image);
        let mut backend = DiskBackend::from_file(file).expect("valid seekable zstd");

        assert_eq!(backend.len(), expected.len() as u64);

        // Read across frame 0 -> frame 1 boundary.
        let mut buf = vec![0u8; 3000];
        let n = backend.read_at(3000, &mut buf).unwrap();
        assert_eq!(n, 3000);
        assert_eq!(&buf[..], &expected[3000..6000]);

        // Read into last frame and past EOF.
        let mut tail = vec![0u8; 2048];
        let n = backend.read_at(8000, &mut tail).unwrap();
        assert_eq!(n, expected.len() - 8000);
        assert_eq!(&tail[..n], &expected[8000..]);

        // Read at EOF returns 0.
        assert_eq!(
            backend.read_at(expected.len() as u64, &mut tail).unwrap(),
            0
        );
    }

    #[test]
    fn seekable_zstd_with_checksum_entries() {
        let c0 = b"hello crostini seekable zstd with checksums";
        let image = build_seekable_zstd_image(&[c0], false, true);
        let file = write_temp_file(&image);
        let mut backend = DiskBackend::from_file(file).expect("valid checksum seek table");
        assert_eq!(backend.len(), c0.len() as u64);

        let mut buf = vec![0u8; c0.len()];
        assert_eq!(backend.read_at(0, &mut buf).unwrap(), c0.len());
        assert_eq!(&buf, c0);
    }

    #[test]
    fn reject_non_seekable_zstd_and_corrupt_seek_table() {
        // Regular non-seekable zstd archive.
        let plain = zstd::bulk::compress(b"not a seekable archive", 0).unwrap();
        let err = DiskBackend::from_file(write_temp_file(&plain))
            .err()
            .unwrap();
        assert_eq!(err.kind(), ErrorKind::InvalidData);

        // Reserved flags set in footer.
        let mut bad_flags = build_seekable_zstd_image(&[b"abc"], false, false);
        let idx = bad_flags.len() - 5;
        bad_flags[idx] = 0x04;
        assert!(DiskBackend::from_file(write_temp_file(&bad_flags)).is_err());

        // Corrupt skippable magic before seek table.
        let mut bad_magic = build_seekable_zstd_image(&[b"abc"], false, false);
        let hdr_pos = bad_magic.len() - 9 - 8 - 8;
        bad_magic[hdr_pos] ^= 0xff;
        assert!(DiskBackend::from_file(write_temp_file(&bad_magic)).is_err());

        // Oversized frame size claimed in seek table entry.
        let mut huge_frame = build_seekable_zstd_image(&[b"abc"], false, false);
        let entry_pos = huge_frame.len() - 9 - 8;
        huge_frame[entry_pos + 4..entry_pos + 8]
            .copy_from_slice(&((MAX_FRAME_SIZE as u32) + 1).to_le_bytes());
        assert!(DiskBackend::from_file(write_temp_file(&huge_frame)).is_err());
    }

    #[test]
    fn raw_btrfs_fallback_and_non_btrfs_rejection() {
        let mut raw = vec![0u8; 0x11000];
        raw[BTRFS_MAGIC_OFFSET as usize..BTRFS_MAGIC_OFFSET as usize + 8]
            .copy_from_slice(BTRFS_MAGIC);
        raw[0x10500] = 0x42;

        let mut backend = DiskBackend::from_file(write_temp_file(&raw)).expect("raw btrfs");
        assert_eq!(backend.len(), raw.len() as u64);
        let mut out = [0u8; 16];
        assert_eq!(backend.read_at(0x10500, &mut out).unwrap(), 16);
        assert_eq!(out[0], 0x42);

        // Arbitrary raw file without btrfs magic must fail.
        let not_btrfs = vec![0xAAu8; 0x11000];
        assert!(DiskBackend::from_file(write_temp_file(&not_btrfs)).is_err());
    }
}
