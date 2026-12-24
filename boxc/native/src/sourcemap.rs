//! Standard V3 JSON sourcemap parser and greatest-lower-bound position lookup.

use serde::{Deserialize, Serialize};

use crate::{CompileError, DiagnosticKind};

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
pub(crate) struct OriginalPosition {
    pub(crate) source: String,
    pub(crate) line: u32,
    pub(crate) column: u32,
    pub(crate) name: Option<String>,
}

#[derive(Deserialize)]
struct RawSourceMap {
    version: u32,
    #[serde(default)]
    sources: Vec<Option<String>>,
    #[serde(default)]
    names: Vec<String>,
    #[serde(default)]
    mappings: String,
}

#[derive(Clone, Copy, Debug)]
struct Token {
    gen_line: u32,
    gen_col: u32,
    src_idx: u32,
    src_line: u32,
    src_col: u32,
    name_idx: Option<u32>,
}

fn syntax_err(msg: impl Into<String>) -> CompileError {
    CompileError {
        kind: DiagnosticKind::Syntax,
        message: msg.into(),
        position: None,
    }
}

fn decode_b64(byte: u8) -> Option<u32> {
    match byte {
        b'A'..=b'Z' => Some((byte - b'A') as u32),
        b'a'..=b'z' => Some((byte - b'a') as u32 + 26),
        b'0'..=b'9' => Some((byte - b'0') as u32 + 52),
        b'+' => Some(62),
        b'/' => Some(63),
        _ => None,
    }
}

fn decode_vlq(bytes: &[u8], pos: &mut usize) -> Result<i64, CompileError> {
    let mut result: u64 = 0;
    let mut shift: u32 = 0;
    loop {
        let Some(&byte) = bytes.get(*pos) else {
            return Err(syntax_err("unexpected end of VLQ segment in sourcemap"));
        };
        *pos += 1;
        let digit = decode_b64(byte)
            .ok_or_else(|| syntax_err("invalid base64 character in sourcemap VLQ"))?;
        let continuation = (digit & 32) != 0;
        let value = u64::from(digit & 31);
        if shift >= 60 {
            return Err(syntax_err("VLQ integer overflow in sourcemap"));
        }
        result |= value << shift;
        shift += 5;
        if !continuation {
            break;
        }
    }
    let negative = (result & 1) != 0;
    let magnitude = (result >> 1) as i64;
    Ok(if negative { -magnitude } else { magnitude })
}

fn decode_tokens(mappings: &str) -> Result<Vec<Token>, CompileError> {
    let mut tokens = Vec::new();
    let mut src_idx: i64 = 0;
    let mut src_line: i64 = 0;
    let mut src_col: i64 = 0;
    let mut name_idx: i64 = 0;

    for (line_idx, line) in mappings.split(';').enumerate() {
        if line.is_empty() {
            continue;
        }
        let gen_line = u32::try_from(line_idx)
            .map_err(|_| syntax_err("sourcemap generated line index overflow"))?;
        let mut gen_col: i64 = 0;
        for segment in line.split(',') {
            if segment.is_empty() {
                continue;
            }
            let bytes = segment.as_bytes();
            let mut pos = 0usize;
            let mut fields = [0i64; 5];
            let mut count = 0usize;
            while pos < bytes.len() {
                let val = decode_vlq(bytes, &mut pos)?;
                if count < fields.len() {
                    fields[count] = val;
                    count += 1;
                } else {
                    return Err(syntax_err("sourcemap segment has too many VLQ fields"));
                }
            }
            if count == 0 {
                continue;
            }
            gen_col = gen_col
                .checked_add(fields[0])
                .ok_or_else(|| syntax_err("sourcemap generated column overflow"))?;
            if count >= 4 {
                src_idx = src_idx
                    .checked_add(fields[1])
                    .ok_or_else(|| syntax_err("sourcemap source index overflow"))?;
                src_line = src_line
                    .checked_add(fields[2])
                    .ok_or_else(|| syntax_err("sourcemap source line overflow"))?;
                src_col = src_col
                    .checked_add(fields[3])
                    .ok_or_else(|| syntax_err("sourcemap source column overflow"))?;
                let resolved_name = if count >= 5 {
                    name_idx = name_idx
                        .checked_add(fields[4])
                        .ok_or_else(|| syntax_err("sourcemap name index overflow"))?;
                    Some(
                        u32::try_from(name_idx)
                            .map_err(|_| syntax_err("negative sourcemap name index"))?,
                    )
                } else {
                    None
                };
                if gen_col >= 0 && src_idx >= 0 && src_line >= 0 && src_col >= 0 {
                    tokens.push(Token {
                        gen_line,
                        gen_col: u32::try_from(gen_col).unwrap_or(u32::MAX),
                        src_idx: u32::try_from(src_idx).unwrap_or(u32::MAX),
                        src_line: u32::try_from(src_line).unwrap_or(u32::MAX),
                        src_col: u32::try_from(src_col).unwrap_or(u32::MAX),
                        name_idx: resolved_name,
                    });
                }
            }
        }
    }
    tokens.sort_by_key(|t| (t.gen_line, t.gen_col));
    Ok(tokens)
}

fn strip_leading_dot_slash(path: &str) -> String {
    let mut current = path;
    while let Some(rest) = current.strip_prefix("./") {
        current = rest;
    }
    current.to_owned()
}

/// Parses a V3 sourcemap JSON string and performs a greatest-lower-bound lookup
/// for 0-based `(gen_line, gen_col)`.
pub(crate) fn lookup_v3(
    map_json: &str,
    gen_line: u32,
    gen_col: u32,
) -> Result<Option<OriginalPosition>, CompileError> {
    let raw: RawSourceMap = serde_json::from_str(map_json)
        .map_err(|err| syntax_err(format!("invalid sourcemap JSON: {err}")))?;
    if raw.version != 3 {
        return Err(syntax_err(format!(
            "unsupported sourcemap version: {} (expected 3)",
            raw.version
        )));
    }
    let tokens = decode_tokens(&raw.mappings)?;
    if tokens.is_empty() {
        return Ok(None);
    }
    let idx = tokens.partition_point(|t| (t.gen_line, t.gen_col) <= (gen_line, gen_col));
    if idx == 0 {
        return Ok(None);
    }
    let token = tokens[idx - 1];
    if token.gen_line != gen_line {
        return Ok(None);
    }
    let source_raw = raw
        .sources
        .get(token.src_idx as usize)
        .and_then(|s| s.as_deref())
        .unwrap_or("");
    let name = token
        .name_idx
        .and_then(|i| raw.names.get(i as usize))
        .cloned();
    Ok(Some(OriginalPosition {
        source: strip_leading_dot_slash(source_raw),
        line: token.src_line,
        column: token.src_col,
        name,
    }))
}
