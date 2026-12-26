//! Android Sparse Image (`0xED26FF3A`) header parser and pure-Rust encoder.
//!
//! Header parser adapted from `theatlasteam/wizard` (MIT License).

use std::fs::{self, File};
use std::io::{BufWriter, Read, Write};
use std::path::Path;

use serde::{Deserialize, Serialize};

use crate::FirmwareError;
use crate::extract::{CHUNK_TYPE_DONT_CARE, CHUNK_TYPE_FILL, CHUNK_TYPE_RAW};

/// Little-endian magic number at byte offset 0 of an Android sparse image.
pub const SPARSE_HEADER_MAGIC: u32 = 0xED26_FF3A;

/// Size in bytes of the fixed Android sparse image file header.
pub const SPARSE_HEADER_SIZE: usize = 28;

/// Standard size in bytes of an Android sparse chunk header.
pub const SPARSE_CHUNK_HEADER_SIZE: usize = 12;

/// Minimum size in bytes of a sparse chunk header.
const MIN_CHUNK_HEADER_SIZE: u16 = 12;

/// Default sparse block size (4 KiB, matching ext4).
pub const DEFAULT_SPARSE_BLOCK_SIZE: u32 = 4096;

/// Parsed Android Sparse Image header.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct SparseHeader {
    pub magic: u32,
    pub major_version: u16,
    pub minor_version: u16,
    pub file_hdr_sz: u16,
    pub chunk_hdr_sz: u16,
    pub blk_sz: u32,
    pub total_blks: u32,
    pub total_chunks: u32,
    pub image_checksum: u32,
    pub uncompressed_bytes: u64,
}

/// Statistics returned by [`encode_sparse_image`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct SparseEncodeStats {
    pub raw_bytes: u64,
    pub sparse_bytes: u64,
    pub blk_sz: u32,
    pub total_blks: u32,
    pub total_chunks: u32,
    pub raw_chunks: u32,
    pub fill_chunks: u32,
    pub dont_care_chunks: u32,
}

/// Returns `true` if `data` begins with the Android sparse image magic.
pub fn is_sparse_image(data: &[u8]) -> bool {
    data.len() >= 4 && read_u32_le(data, 0) == SPARSE_HEADER_MAGIC
}

/// Parses an Android Sparse Image header from the beginning of `data`.
pub fn parse_sparse_header(data: &[u8]) -> Result<SparseHeader, FirmwareError> {
    if data.len() < SPARSE_HEADER_SIZE {
        return Err(FirmwareError::InvalidSparse(format!(
            "header too short: {} bytes (need at least {SPARSE_HEADER_SIZE})",
            data.len()
        )));
    }

    let magic = read_u32_le(data, 0);
    if magic != SPARSE_HEADER_MAGIC {
        return Err(FirmwareError::InvalidSparse(format!(
            "unexpected magic: {magic:#010x} (expected {SPARSE_HEADER_MAGIC:#010x})"
        )));
    }

    let major_version = read_u16_le(data, 4);
    let minor_version = read_u16_le(data, 6);
    let file_hdr_sz = read_u16_le(data, 8);
    let chunk_hdr_sz = read_u16_le(data, 10);
    let blk_sz = read_u32_le(data, 12);
    let total_blks = read_u32_le(data, 16);
    let total_chunks = read_u32_le(data, 20);
    let image_checksum = read_u32_le(data, 24);

    if usize::from(file_hdr_sz) < SPARSE_HEADER_SIZE {
        return Err(FirmwareError::InvalidSparse(format!(
            "invalid file_hdr_sz: {file_hdr_sz}"
        )));
    }
    if chunk_hdr_sz < MIN_CHUNK_HEADER_SIZE {
        return Err(FirmwareError::InvalidSparse(format!(
            "invalid chunk_hdr_sz: {chunk_hdr_sz}"
        )));
    }

    let uncompressed_bytes = u64::from(blk_sz)
        .checked_mul(u64::from(total_blks))
        .ok_or_else(|| FirmwareError::InvalidSparse("uncompressed size overflow".to_string()))?;

    Ok(SparseHeader {
        magic,
        major_version,
        minor_version,
        file_hdr_sz,
        chunk_hdr_sz,
        blk_sz,
        total_blks,
        total_chunks,
        image_checksum,
        uncompressed_bytes,
    })
}

/// Describes one coalesced chunk in a sparse encoding pass.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum PendingChunk {
    Raw { start_blk: u32, blks: u32 },
    Fill { pattern: [u8; 4], blks: u32 },
    #[allow(dead_code)]
    DontCare { blks: u32 },
}

/// Encodes a raw disk image file into an Android Sparse Image (`0xED26FF3A` v1.0)
/// emitting `RAW` and `FILL` chunks (zero blocks use explicit `FILL(0x00000000)`
/// instead of `DONT_CARE` so MediaTek LK bootloaders actually zero stale blocks
/// such as unused ext4 inode tables).
///
/// The input size must be a multiple of `blk_sz` (or it is zero-padded in the
/// final block if smaller). Output is round-trip identical when decoded by both
/// [`crate::extract::unsparse_image`] and Android's `simg2img`.
pub fn encode_sparse_image(
    raw_path: &Path,
    out_sparse_path: &Path,
    blk_sz: u32,
) -> Result<SparseEncodeStats, FirmwareError> {
    const MAX_FILL_BLKS: u32 = 4096; // 16 MiB at 4 KiB blocks for smooth fastboot resparse
    if blk_sz == 0 || !blk_sz.is_multiple_of(4) {
        return Err(FirmwareError::InvalidSparse(format!(
            "invalid sparse block size {blk_sz} (must be non-zero multiple of 4)"
        )));
    }
    if let Some(parent) = out_sparse_path.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
    }

    let raw_bytes = fs::metadata(raw_path)?.len();
    let blk_sz_u64 = u64::from(blk_sz);
    let total_blks_u64 = raw_bytes.div_ceil(blk_sz_u64);
    let total_blks = u32::try_from(total_blks_u64).map_err(|_| {
        FirmwareError::InvalidSparse("raw image too large for u32 sparse block count".to_string())
    })?;

    // Pass 1: classify blocks and coalesce contiguous RAW / FILL / DONT_CARE runs.
    let mut chunks: Vec<PendingChunk> = Vec::new();
    let mut raw_chunks = 0u32;
    let mut fill_chunks = 0u32;
    let dont_care_chunks = 0u32;
    {
        let mut reader = File::open(raw_path)?;
        let mut block = vec![0u8; blk_sz as usize];
        // Guard against single RAW chunk exceeding u32::MAX total_sz bytes.
        let max_raw_blks = (u32::MAX as u64 - SPARSE_CHUNK_HEADER_SIZE as u64) / blk_sz_u64;
        let max_raw_blks = max_raw_blks.min(u32::MAX as u64).max(1) as u32;

        for blk_idx in 0..total_blks {
            read_block_zero_padded(&mut reader, &mut block)?;
            match classify_block(&block) {
                BlockKind::Zero => {
                    let pattern = [0u8; 4];
                    if let Some(PendingChunk::Fill {
                        pattern: prev,
                        blks,
                    }) = chunks.last_mut()
                        && *prev == pattern
                        && *blks < MAX_FILL_BLKS
                    {
                        *blks += 1;
                    } else {
                        chunks.push(PendingChunk::Fill { pattern, blks: 1 });
                        fill_chunks += 1;
                    }
                }
                BlockKind::Fill(pattern) => {
                    if let Some(PendingChunk::Fill {
                        pattern: prev,
                        blks,
                    }) = chunks.last_mut()
                        && *prev == pattern
                        && *blks < MAX_FILL_BLKS
                    {
                        *blks += 1;
                    } else {
                        chunks.push(PendingChunk::Fill { pattern, blks: 1 });
                        fill_chunks += 1;
                    }
                }
                BlockKind::Raw => {
                    if let Some(PendingChunk::Raw { blks, .. }) = chunks.last_mut()
                        && *blks < max_raw_blks
                    {
                        *blks += 1;
                    } else {
                        chunks.push(PendingChunk::Raw {
                            start_blk: blk_idx,
                            blks: 1,
                        });
                        raw_chunks += 1;
                    }
                }
            }
        }
    }

    let total_chunks = u32::try_from(chunks.len()).map_err(|_| {
        FirmwareError::InvalidSparse("too many sparse chunks for u32 counter".to_string())
    })?;

    // Pass 2: stream header + chunk headers + payloads.
    let mut reader = File::open(raw_path)?;
    let mut writer = BufWriter::with_capacity(64 * 1024, File::create(out_sparse_path)?);

    let mut hdr = [0u8; SPARSE_HEADER_SIZE];
    put_u32_le(&mut hdr, 0, SPARSE_HEADER_MAGIC);
    put_u16_le(&mut hdr, 4, 1); // major_version
    put_u16_le(&mut hdr, 6, 0); // minor_version
    put_u16_le(&mut hdr, 8, SPARSE_HEADER_SIZE as u16);
    put_u16_le(&mut hdr, 10, SPARSE_CHUNK_HEADER_SIZE as u16);
    put_u32_le(&mut hdr, 12, blk_sz);
    put_u32_le(&mut hdr, 16, total_blks);
    put_u32_le(&mut hdr, 20, total_chunks);
    put_u32_le(&mut hdr, 24, 0); // image_checksum (0 = unused)
    writer.write_all(&hdr)?;

    let mut sparse_bytes = SPARSE_HEADER_SIZE as u64;
    let mut block = vec![0u8; blk_sz as usize];

    for chunk in &chunks {
        match *chunk {
            PendingChunk::Raw { start_blk, blks } => {
                let data_sz = (u64::from(blks) * blk_sz_u64) as u32;
                let total_sz = SPARSE_CHUNK_HEADER_SIZE as u32 + data_sz;
                write_chunk_header(&mut writer, CHUNK_TYPE_RAW, blks, total_sz)?;
                let mut cur_blk = start_blk;
                for _ in 0..blks {
                    read_block_zero_padded(&mut reader, &mut block)?;
                    writer.write_all(&block)?;
                    cur_blk = cur_blk.wrapping_add(1);
                }
                let _ = cur_blk;
                sparse_bytes += u64::from(total_sz);
            }
            PendingChunk::Fill { pattern, blks } => {
                let total_sz = SPARSE_CHUNK_HEADER_SIZE as u32 + 4;
                write_chunk_header(&mut writer, CHUNK_TYPE_FILL, blks, total_sz)?;
                writer.write_all(&pattern)?;
                // Advance input stream past the filled blocks.
                let skip_bytes = u64::from(blks) * blk_sz_u64;
                skip_input(&mut reader, skip_bytes, &mut block)?;
                sparse_bytes += u64::from(total_sz);
            }
            PendingChunk::DontCare { blks } => {
                let total_sz = SPARSE_CHUNK_HEADER_SIZE as u32;
                write_chunk_header(&mut writer, CHUNK_TYPE_DONT_CARE, blks, total_sz)?;
                let skip_bytes = u64::from(blks) * blk_sz_u64;
                skip_input(&mut reader, skip_bytes, &mut block)?;
                sparse_bytes += u64::from(total_sz);
            }
        }
    }

    writer.flush()?;

    Ok(SparseEncodeStats {
        raw_bytes,
        sparse_bytes,
        blk_sz,
        total_blks,
        total_chunks,
        raw_chunks,
        fill_chunks,
        dont_care_chunks,
    })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum BlockKind {
    Zero,
    Fill([u8; 4]),
    Raw,
}

fn classify_block(block: &[u8]) -> BlockKind {
    if block.len() < 4 || !block.len().is_multiple_of(4) {
        return BlockKind::Raw;
    }
    let first: [u8; 4] = [block[0], block[1], block[2], block[3]];
    for chunk in block[4..].as_chunks::<4>().0 {
        if *chunk != first {
            return BlockKind::Raw;
        }
    }
    if first == [0, 0, 0, 0] {
        BlockKind::Zero
    } else {
        BlockKind::Fill(first)
    }
}

fn read_block_zero_padded(reader: &mut File, buf: &mut [u8]) -> Result<(), FirmwareError> {
    let mut filled = 0usize;
    while filled < buf.len() {
        let n = reader.read(&mut buf[filled..])?;
        if n == 0 {
            buf[filled..].fill(0);
            break;
        }
        filled += n;
    }
    Ok(())
}

fn skip_input(reader: &mut File, mut bytes: u64, scratch: &mut [u8]) -> Result<(), FirmwareError> {
    while bytes > 0 {
        let want = bytes.min(scratch.len() as u64) as usize;
        let n = reader.read(&mut scratch[..want])?;
        if n == 0 {
            break;
        }
        bytes -= n as u64;
    }
    Ok(())
}

fn write_chunk_header<W: Write>(
    writer: &mut W,
    chunk_type: u16,
    chunk_sz_blks: u32,
    total_sz: u32,
) -> Result<(), FirmwareError> {
    let mut ch = [0u8; SPARSE_CHUNK_HEADER_SIZE];
    put_u16_le(&mut ch, 0, chunk_type);
    put_u16_le(&mut ch, 2, 0); // reserved
    put_u32_le(&mut ch, 4, chunk_sz_blks);
    put_u32_le(&mut ch, 8, total_sz);
    writer.write_all(&ch)?;
    Ok(())
}

fn read_u16_le(buf: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes([buf[offset], buf[offset + 1]])
}

fn read_u32_le(buf: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes([
        buf[offset],
        buf[offset + 1],
        buf[offset + 2],
        buf[offset + 3],
    ])
}

fn put_u16_le(buf: &mut [u8], offset: usize, val: u16) {
    buf[offset..offset + 2].copy_from_slice(&val.to_le_bytes());
}

fn put_u32_le(buf: &mut [u8], offset: usize, val: u32) {
    buf[offset..offset + 4].copy_from_slice(&val.to_le_bytes());
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::extract::unsparse_image;

    #[test]
    fn sparse_encode_decode_roundtrip_all_chunk_types() {
        let dir = std::env::temp_dir().join(format!("backdroid-sparse-rt-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        let raw_in = dir.join("raw.img");
        let sparse_path = dir.join("test.sparse.img");
        let raw_out = dir.join("unsparsed.img");

        // Build 16 blocks (64 KiB): zero, fill(0xDEADBEEF), raw, zero, fill, raw
        let mut data = Vec::with_capacity(16 * 4096);
        data.extend(std::iter::repeat_n(0u8, 3 * 4096)); // DONT_CARE
        for _ in 0..(2 * 1024) {
            data.extend_from_slice(&0xDEAD_BEEFu32.to_le_bytes()); // FILL
        }
        let raw_blk: Vec<u8> = (0..4096).map(|i| (i * 37 + 13) as u8).collect();
        data.extend_from_slice(&raw_blk); // RAW
        data.extend(std::iter::repeat_n(0u8, 4 * 4096)); // DONT_CARE
        for _ in 0..1024 {
            data.extend_from_slice(&0xCAFE_BABEu32.to_le_bytes()); // FILL
        }
        data.extend(std::iter::repeat_n(0x42u8, 5 * 4096)); // FILL (0x42424242)
        assert_eq!(data.len(), 16 * 4096);
        fs::write(&raw_in, &data).unwrap();

        let stats = encode_sparse_image(&raw_in, &sparse_path, DEFAULT_SPARSE_BLOCK_SIZE).unwrap();
        assert_eq!(stats.total_blks, 16);
        assert_eq!(stats.dont_care_chunks, 0);
        assert_eq!(stats.fill_chunks, 5);
        assert_eq!(stats.raw_chunks, 1);
        assert!(stats.sparse_bytes < stats.raw_bytes);

        let unstats = unsparse_image(&sparse_path, &raw_out).unwrap();
        assert_eq!(unstats.blocks_written, 16);
        assert_eq!(unstats.bytes_written, data.len() as u64);
        assert_eq!(fs::read(&raw_out).unwrap(), data);

        // Cross-check with host simg2img if available.
        if let Ok(status) = std::process::Command::new("simg2img")
            .arg(&sparse_path)
            .arg(dir.join("simg2img_out.img"))
            .status()
            && status.success()
        {
            assert_eq!(fs::read(dir.join("simg2img_out.img")).unwrap(), data);
        }

        let _ = fs::remove_dir_all(&dir);
    }
}
