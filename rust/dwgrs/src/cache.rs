// cache.rs - write the plugin's "DWGVCACHE" model file (format v1).

use std::fs::File;
use std::io::{BufWriter, Write};
use std::os::windows::fs::MetadataExt;
use std::path::{Path, PathBuf};

use crate::model::*;

fn cache_dir() -> Option<PathBuf> {
    let base = std::env::var_os("LOCALAPPDATA")?;
    let dir = Path::new(&base).join("DwgViewer").join("cache");
    std::fs::create_dir_all(&dir).ok()?;
    Some(dir)
}

/// Same FNV-1a as src/model.c:cache_name(): lower-case ASCII letters only,
/// over UTF-16 code units.
pub fn cache_file_name(path: &str) -> String {
    let mut h: u64 = 1469598103934665603;
    for u in path.encode_utf16() {
        let c = if (b'A' as u16..=b'Z' as u16).contains(&u) {
            u + 32
        } else {
            u
        };
        h ^= c as u64;
        h = h.wrapping_mul(1099511628211);
    }
    format!("{:016x}.dwgc", h)
}

fn wu8<W: Write>(w: &mut W, v: u8) -> std::io::Result<()> {
    w.write_all(&[v])
}
fn wu32<W: Write>(w: &mut W, v: u32) -> std::io::Result<()> {
    w.write_all(&v.to_le_bytes())
}
fn wi32<W: Write>(w: &mut W, v: i32) -> std::io::Result<()> {
    w.write_all(&v.to_le_bytes())
}
fn wu64<W: Write>(w: &mut W, v: u64) -> std::io::Result<()> {
    w.write_all(&v.to_le_bytes())
}
fn wf64<W: Write>(w: &mut W, v: f64) -> std::io::Result<()> {
    w.write_all(&v.to_le_bytes())
}

fn write_model<W: Write>(w: &mut W, m: &Model) -> std::io::Result<()> {
    let mut ver = [0u8; 32];
    let vb = m.version.as_bytes();
    let n = vb.len().min(31);
    ver[..n].copy_from_slice(&vb[..n]);
    w.write_all(&ver)?;
    wu32(w, m.obj_count)?;
    wu32(w, m.n_texts)?;
    wi32(w, m.render_block)?;
    wu8(w, if m.has_content { 1 } else { 0 })?;
    wf64(w, m.xmin)?;
    wf64(w, m.ymin)?;
    wf64(w, m.xmax)?;
    wf64(w, m.ymax)?;
    wu32(w, m.blocks.len() as u32)?;

    for b in &m.blocks {
        wi32(w, b.id)?;
        wu32(w, b.prims.len() as u32)?;
        wu32(w, b.inserts.len() as u32)?;
        for p in &b.prims {
            wu8(w, p.kind)?;
            wu8(w, p.fill)?;
            wu8(w, p.pen)?;
            wu32(w, p.color)?;
            if p.kind == KP_TEXT {
                wu32(w, 0)?;
                wf64(w, p.pos.x)?;
                wf64(w, p.pos.y)?;
                wf64(w, p.height)?;
                wf64(w, p.rot)?;
                wf64(w, p.wrap)?;
                wi32(w, p.attach)?;
                wf64(w, p.linespace)?;
                wf64(w, p.wf)?;
                let t: Vec<u16> = p
                    .text
                    .as_deref()
                    .unwrap_or("")
                    .encode_utf16()
                    .collect();
                wu32(w, t.len() as u32)?;
                for u in t {
                    w.write_all(&u.to_le_bytes())?;
                }
            } else {
                wu32(w, p.pts.len() as u32)?;
                for q in &p.pts {
                    wf64(w, q.x)?;
                    wf64(w, q.y)?;
                }
            }
        }
        for i in &b.inserts {
            wf64(w, i.pos.x)?;
            wf64(w, i.pos.y)?;
            wf64(w, i.scale[0])?;
            wf64(w, i.scale[1])?;
            wf64(w, i.rot)?;
            wi32(w, i.target)?;
        }
    }
    Ok(())
}

/// Windows long paths: std::fs passes the path to CreateFileW as-is, so add
/// the \\?\ (or \\?\UNC\) prefix for absolute paths.
pub fn verbatim(p: &str) -> String {
    if p.starts_with(r"\\?\") {
        return p.to_string();
    }
    if let Some(rest) = p.strip_prefix(r"\\") {
        return format!(r"\\?\UNC\{}", rest);
    }
    format!(r"\\?\{}", p)
}

/// Write the cache entry for `src` and return its path. With `out` the file is
/// written exactly there (no directory hashing).
pub fn write_cache(m: &Model, src: &str, out: Option<&str>) -> std::io::Result<PathBuf> {
    let open_path = verbatim(src);
    let meta = std::fs::metadata(&open_path)?;
    let size = meta.len();
    let mtime = meta.last_write_time();

    let path = match out {
        Some(p) => PathBuf::from(p),
        None => {
            let dir = cache_dir().ok_or_else(|| {
                std::io::Error::new(std::io::ErrorKind::NotFound, "LOCALAPPDATA not found")
            })?;
            dir.join(cache_file_name(src))
        }
    };
    let tmp = path.with_extension("dwgc.tmp");

    {
        let f = File::create(&tmp)?;
        let mut w = BufWriter::with_capacity(1 << 20, f);
        w.write_all(b"DWGVCACHE")?;
        wu32(&mut w, 1)?; // format version
        wu64(&mut w, size)?;
        wu64(&mut w, mtime)?;
        let units: Vec<u16> = src.encode_utf16().collect();
        wu32(&mut w, units.len() as u32)?;
        for u in &units {
            w.write_all(&u.to_le_bytes())?;
        }
        write_model(&mut w, m)?;
        w.flush()?;
    }
    std::fs::rename(&tmp, &path)?;
    Ok(path)
}
