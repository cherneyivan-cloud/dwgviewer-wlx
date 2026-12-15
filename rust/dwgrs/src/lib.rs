// dwgrs - DWG reader for the DwgViewer plugin, built on acadrust.
//
// The plugin loads this DLL next to itself and calls `dwg_rs_build_cache`
// when it has to parse a file that is not in the disk cache yet. The cache
// is written in the plugin's own "DWGVCACHE" format, so the C side keeps
// using its normal cache loader and renderer.

mod aci;
mod build;
mod cache;
mod model;

use std::ffi::c_int;
use std::panic::{catch_unwind, AssertUnwindSafe};

fn utf16_to_string(ptr: *const u16) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    let mut len = 0usize;
    unsafe {
        while *ptr.add(len) != 0 {
            len += 1;
            if len > 32767 {
                return None;
            }
        }
        let slice = std::slice::from_raw_parts(ptr, len);
        String::from_utf16(slice).ok()
    }
}

fn write_error(err: *mut u8, errlen: c_int, msg: &str) {
    if err.is_null() || errlen <= 1 {
        return;
    }
    let bytes = msg.as_bytes();
    let n = bytes.len().min((errlen as usize) - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), err, n);
        *err.add(n) = 0;
    }
}

/// Strict read first; if acadrust rejects the file, retry in failsafe mode
/// (it skips broken records instead of failing the whole drawing).
fn read_document(path: &str) -> Result<acadrust::CadDocument, String> {
    match acadrust::DwgReader::from_file(path).and_then(|mut r| r.read()) {
        Ok(doc) => Ok(doc),
        Err(first) => {
            let opts = acadrust::DwgReadOptions {
                failsafe: true,
                ..Default::default()
            };
            acadrust::DwgReader::from_file_with_options(path, opts)
                .and_then(|mut r| r.read())
                .map_err(|e| format!("strict: {first:?}; failsafe: {e:?}"))
        }
    }
}

fn build_cache(src: &str, dst: &str) -> Result<(), String> {
    let open_path = cache::verbatim(src);
    let doc = read_document(&open_path)?;
    let version = format!("{:?}", doc.version);
    let model = build::build(&doc, &version);
    cache::write_cache(&model, src, Some(dst)).map_err(|e| format!("{e:?}"))?;
    Ok(())
}

/// Build the plugin cache for `src` at `dst`.
/// Returns 0 on success, non-zero on failure (message in `err` when given).
///
/// # Safety
/// `src` and `dst` must be NUL-terminated UTF-16 strings; `err` must point to
/// at least `errlen` writable bytes (or be NULL).
#[no_mangle]
pub extern "C" fn dwg_rs_build_cache(
    src: *const u16,
    dst: *const u16,
    err: *mut u8,
    errlen: c_int,
) -> c_int {
    let src = match utf16_to_string(src) {
        Some(s) => s,
        None => {
            write_error(err, errlen, "invalid source path");
            return 1;
        }
    };
    let dst = match utf16_to_string(dst) {
        Some(s) => s,
        None => {
            write_error(err, errlen, "invalid target path");
            return 1;
        }
    };

    let result = catch_unwind(AssertUnwindSafe(|| build_cache(&src, &dst)));
    match result {
        Ok(Ok(())) => 0,
        Ok(Err(msg)) => {
            write_error(err, errlen, &msg);
            2
        }
        Err(_) => {
            write_error(err, errlen, "panic in acadrust reader");
            3
        }
    }
}

/// Library version, for diagnostics.
#[no_mangle]
pub extern "C" fn dwg_rs_version() -> c_int {
    1
}
