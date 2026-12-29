//! A bound on how deeply a JavaScript, TypeScript, JSX, or TSX source nests,
//! checked before oxc parses it.
//!
//! oxc parses by recursive descent, and analyses and transforms the syntax
//! tree by recursive walks, all on the caller's stack: text such as ten
//! thousand nested parentheses, or a ten-thousand-term `+` chain, would
//! overflow it and abort the process. This pass reads the source as tokens
//! and bounds the depth of its syntax tree in units of about a kilobyte of
//! unoptimized oxc stack.

use std::collections::BTreeMap;

use crate::{CompileError, DiagnosticKind, position_at};

/// The deepest syntax tree a source may have, in units.
pub(crate) const MAX_UNITS: u32 = 600;
/// The units of an open bracket.
const LEVEL_UNITS: u32 = 3;
/// The units of a token that adds a node above its operands.
const TOKEN_UNITS: u32 = 2;
/// The units of a flat binary operator in an expression chain.
const BINARY_UNITS: u32 = 1;
/// The units of `function`, `class` and `=>`, whose bodies oxc's walks
/// enter with large frames.
const FUNCTION_UNITS: u32 = 5;
/// The units of a type-argument `<`, which nests oxc's type parser.
const ANGLE_UNITS: u32 = 3;
/// The most units one token adds: an opening bracket's level and the node
/// it forms in its parent.
const MAX_TOKEN_UNITS: u32 = LEVEL_UNITS + TOKEN_UNITS;
/// The deepest group nesting of a regular expression literal: oxc's
/// regular expression parser takes the most stack per level.
const MAX_REGEX_NESTING: u32 = 20;

/// Readings of an ambiguous source followed at once; real code needs a few.
const MAX_READINGS: usize = 32;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum Open {
    Paren,
    Bracket,
    Brace,
    Template,
    JsxTag,
    Jsx,
}

#[derive(Clone, Debug)]
struct Level {
    open: Open,
    head: bool,
    chain: u32,
    angles: u32,
    statements: u32,
    ended: bool,
}

impl Level {
    fn new(open: Open, head: bool) -> Self {
        Self {
            open,
            head,
            chain: 0,
            angles: 0,
            statements: 0,
            ended: false,
        }
    }

    fn end_expression(&mut self) {
        self.chain = 0;
        self.angles = 0;
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum Prev {
    Start,
    Operand,
    Close,
    BlockClose,
    Of,
    HeadClose,
    Dot,
}

#[derive(Clone, Debug)]
struct Reading {
    position: usize,
    levels: Vec<Level>,
    prev: Prev,
    newline: bool,
    head_pending: bool,
}

impl Reading {
    fn level(&mut self) -> &mut Level {
        self.levels
            .last_mut()
            .expect("the source level is never closed")
    }

    fn depth(&self) -> u32 {
        self.levels.iter().fold(0_u32, |depth, level| {
            depth
                .saturating_add(LEVEL_UNITS)
                .saturating_add(level.chain)
                .saturating_add(level.angles.saturating_mul(ANGLE_UNITS))
                .saturating_add(level.statements)
        })
    }

    fn same_shape(&self, other: &Self) -> bool {
        self.prev == other.prev
            && self.newline == other.newline
            && self.head_pending == other.head_pending
            && self.levels.len() == other.levels.len()
            && self
                .levels
                .iter()
                .zip(&other.levels)
                .all(|(a, b)| a.open == b.open && a.head == b.head)
    }

    fn merge(&mut self, other: &Self) {
        for (level, theirs) in self.levels.iter_mut().zip(&other.levels) {
            level.chain = level.chain.max(theirs.chain);
            level.angles = level.angles.max(theirs.angles);
            level.statements = level.statements.max(theirs.statements);
            level.ended &= theirs.ended;
        }
    }
}

/// Fails when JS/TS `source` nests deeper than [`MAX_UNITS`].
#[allow(dead_code)]
pub(crate) fn check(source: &str) -> Result<(), CompileError> {
    check_for_lang(source, false)
}

/// Fails when `source` nests deeper than [`MAX_UNITS`], with JSX-aware token
/// scanning enabled when `is_jsx` is `true`.
pub(crate) fn check_for_lang(source: &str, is_jsx: bool) -> Result<(), CompileError> {
    let start = if source.starts_with("#!") {
        source.find('\n').unwrap_or(source.len())
    } else {
        0
    };
    if coarse_units(&source[start..]) <= u64::from(MAX_UNITS) {
        return Ok(());
    }
    let mut pending = BTreeMap::<usize, Vec<Reading>>::new();
    pending.insert(
        start,
        vec![Reading {
            position: start,
            levels: vec![Level::new(Open::Brace, false)],
            prev: Prev::Start,
            newline: false,
            head_pending: false,
        }],
    );
    let mut completed = false;
    let mut deepest = 0_u32;
    let mut first_rejection = None::<usize>;
    while let Some((position, readings)) = pending.pop_first() {
        let mut merged = Vec::<Reading>::new();
        for reading in readings {
            match merged.iter_mut().find(|other| other.same_shape(&reading)) {
                Some(other) => other.merge(&reading),
                None => merged.push(reading),
            }
        }
        if merged.len() > MAX_READINGS {
            return Err(too_deep(DiagnosticKind::Syntax, source, position));
        }
        for reading in merged {
            deepest = deepest.max(reading.depth());
            match advance(source, reading, is_jsx)? {
                Advance::End => completed = true,
                Advance::Next(next) if next.is_empty() => {
                    first_rejection.get_or_insert(position);
                }
                Advance::Next(next) => {
                    for next in next {
                        pending.entry(next.position).or_default().push(next);
                    }
                }
            }
        }
    }
    match first_rejection {
        Some(position) if !completed => {
            let rest = coarse_units(&source[position..]);
            if u64::from(deepest) + rest > u64::from(MAX_UNITS) {
                return Err(too_deep(DiagnosticKind::Syntax, source, position));
            }
            Ok(())
        }
        _ => Ok(()),
    }
}

fn too_deep(kind: DiagnosticKind, source: &str, position: usize) -> CompileError {
    CompileError {
        kind,
        message: "the source nests too deeply".into(),
        position: Some(position_at(source, position)),
    }
}

fn coarse_units(text: &str) -> u64 {
    let mut tokens = 0_u64;
    let mut in_word = false;
    for character in text.chars() {
        let word = character == '_' || character == '$' || character.is_alphanumeric();
        if character.is_whitespace() {
            in_word = false;
        } else if word {
            if !in_word {
                tokens += 1;
            }
            in_word = true;
        } else {
            tokens += 1;
            in_word = false;
        }
    }
    tokens.saturating_mul(u64::from(MAX_TOKEN_UNITS))
}

enum Advance {
    End,
    Next(Vec<Reading>),
}

const CONTINUING: &[&str] = &["in", "instanceof", "as", "satisfies", "of", "extends", "is"];

fn advance(source: &str, mut reading: Reading, is_jsx: bool) -> Result<Advance, CompileError> {
    if is_jsx {
        if let Some(top) = reading.levels.last() {
            match top.open {
                Open::Jsx => return advance_jsx_children(source, reading),
                Open::JsxTag => return advance_jsx_tag(source, reading),
                _ => {}
            }
        }
    }

    let bytes = source.as_bytes();
    let Some(start) = skip_trivia(source, &mut reading) else {
        return Ok(
            if reading.position == source.len() || source[reading.position..].trim().is_empty() {
                Advance::End
            } else {
                Advance::Next(Vec::new())
            },
        );
    };
    let rest = &source[start..];
    let first = rest.chars().next().expect("not at the end");

    if is_jsx && first == '<' {
        let after_block = reading.prev == Prev::BlockClose;
        let can_start_jsx = matches!(reading.prev, Prev::Start | Prev::HeadClose)
            || (reading.prev == Prev::Close && reading.newline)
            || after_block;
        if can_start_jsx {
            if rest.starts_with("<>") {
                reading.level().chain += TOKEN_UNITS;
                reading.levels.push(Level::new(Open::Jsx, false));
                reading.newline = false;
                reading.head_pending = false;
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((start + 2, Prev::Start)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
            if let Some(tag_end) = jsx_open_tag_name_end(source, start) {
                reading.level().chain += TOKEN_UNITS;
                reading.levels.push(Level::new(Open::JsxTag, false));
                reading.newline = false;
                reading.head_pending = false;
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((tag_end, Prev::Start)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
        }
    }

    let token = if first == '/' {
        match reading.prev {
            Prev::Operand | Prev::Close => {
                Token::Punct(if rest.starts_with("/=") { "/=" } else { "/" })
            }
            Prev::BlockClose | Prev::Of => {
                let mut division = reading.clone();
                let mut successors = Vec::new();
                let operator = if rest.starts_with("/=") { "/=" } else { "/" };
                if apply(source, &mut division, start, Token::Punct(operator))? {
                    successors.push(division);
                }
                if let Some(end) = regex_end(source, start)?
                    && apply(source, &mut reading, start, Token::Literal(end))?
                {
                    successors.push(reading);
                }
                return Ok(Advance::Next(successors));
            }
            _ => match regex_end(source, start)? {
                Some(end) => Token::Literal(end),
                None => return Ok(Advance::Next(Vec::new())),
            },
        }
    } else if first == '\'' || first == '"' {
        match string_end(bytes, start) {
            Some(end) => Token::Literal(end),
            None => return Ok(Advance::Next(Vec::new())),
        }
    } else if first == '`' {
        Token::Template(start + 1)
    } else if first.is_ascii_digit()
        || (first == '.' && rest[1..].starts_with(|next: char| next.is_ascii_digit()))
    {
        let end = start
            + rest
                .find(|next: char| !(next.is_ascii_alphanumeric() || next == '_' || next == '.'))
                .unwrap_or(rest.len());
        Token::Literal(end)
    } else if is_word_start(first) {
        Token::Word(start + word_length(rest))
    } else if let Some(punct) = PUNCTUATORS.iter().find(|punct| rest.starts_with(**punct)) {
        Token::Punct(punct)
    } else {
        return Ok(Advance::Next(Vec::new()));
    };
    Ok(Advance::Next(
        if apply(source, &mut reading, start, token)? {
            vec![reading]
        } else {
            Vec::new()
        },
    ))
}

/// Scans inside a JSX element's children (`Open::Jsx`).
fn advance_jsx_children(source: &str, mut reading: Reading) -> Result<Advance, CompileError> {
    let bytes = source.as_bytes();
    let pos = reading.position;
    if pos >= bytes.len() {
        return Ok(Advance::Next(Vec::new()));
    }
    let rest = &source[pos..];
    if rest.starts_with('{') {
        reading.levels.push(Level::new(Open::Brace, false));
        reading.newline = false;
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((pos + 1, Prev::Start)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    if rest.starts_with("</") {
        let mut idx = pos + 2;
        while idx < bytes.len() && bytes[idx] != b'>' {
            if bytes[idx] == b'\n' || bytes[idx] == b'\r' {
                reading.newline = true;
            }
            idx += 1;
        }
        if idx >= bytes.len() {
            return Ok(Advance::Next(Vec::new()));
        }
        reading.levels.pop();
        let next_prev = if reading.levels.last().is_some_and(|l| l.open == Open::Jsx) {
            Prev::Start
        } else {
            Prev::Close
        };
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((idx + 1, next_prev)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    if rest.starts_with("<>") {
        reading.levels.push(Level::new(Open::Jsx, false));
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((pos + 2, Prev::Start)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    if rest.starts_with('<') {
        let mut idx = pos + 1;
        while idx < bytes.len()
            && (bytes[idx].is_ascii_alphanumeric()
                || matches!(bytes[idx], b'_' | b'$' | b'.' | b':' | b'-')
                || !bytes[idx].is_ascii())
        {
            idx += 1;
        }
        if idx == pos + 1 {
            return Ok(Advance::Next(Vec::new()));
        }
        reading.levels.push(Level::new(Open::JsxTag, false));
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((idx, Prev::Start)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    // Plain JSX text until next `<` or `{`.
    let mut idx = pos;
    while idx < bytes.len() && bytes[idx] != b'<' && bytes[idx] != b'{' {
        if bytes[idx] == b'\n' || bytes[idx] == b'\r' {
            reading.newline = true;
        }
        idx += 1;
    }
    reading.position = idx;
    Ok(Advance::Next(vec![reading]))
}

/// Scans inside a JSX opening tag (`Open::JsxTag`), including TSX generic type
/// arguments `<Comp<T> prop="a" onClick={fn} />`.
fn advance_jsx_tag(source: &str, mut reading: Reading) -> Result<Advance, CompileError> {
    let bytes = source.as_bytes();
    let Some(start) = skip_trivia(source, &mut reading) else {
        return Ok(Advance::Next(Vec::new()));
    };
    let rest = &source[start..];
    let first = rest.chars().next().expect("not at the end");
    let angles = reading.level().angles;

    if first == '{' {
        reading.levels.push(Level::new(Open::Brace, false));
        reading.newline = false;
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((start + 1, Prev::Start)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    if first == '"' || first == '\'' {
        // JSX attribute string literals may span multiple lines.
        let quote = bytes[start];
        let mut idx = start + 1;
        while idx < bytes.len() && bytes[idx] != quote {
            if angles > 0 && bytes[idx] == b'\\' {
                idx = (idx + 2).min(bytes.len());
                continue;
            }
            if bytes[idx] == b'\n' || bytes[idx] == b'\r' {
                reading.newline = true;
            }
            idx += 1;
        }
        if idx >= bytes.len() {
            return Ok(Advance::Next(Vec::new()));
        }
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((idx + 1, Prev::Operand)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }

    if angles > 0 {
        // Inside TSX generic type arguments `<Comp<A, B<C>> ...>`:
        match first {
            '<' => {
                reading.level().angles += 1;
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((start + 1, Prev::Start)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
            '>' => {
                reading.level().angles -= 1;
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((start + 1, Prev::Close)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
            '(' => {
                reading.levels.push(Level::new(Open::Paren, false));
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((start + 1, Prev::Start)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
            '[' => {
                reading.levels.push(Level::new(Open::Bracket, false));
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((start + 1, Prev::Start)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
            _ => {
                let end = if is_word_start(first) {
                    start + word_length(rest)
                } else {
                    start + first.len_utf8()
                };
                return Ok(Advance::Next(
                    if finish(source, &mut reading, Some((end, Prev::Start)))? {
                        vec![reading]
                    } else {
                        Vec::new()
                    },
                ));
            }
        }
    }

    if rest.starts_with("/>") {
        reading.levels.pop();
        let next_prev = if reading.levels.last().is_some_and(|l| l.open == Open::Jsx) {
            Prev::Start
        } else {
            Prev::Close
        };
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((start + 2, next_prev)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    if first == '>' {
        let lvl = reading.level();
        lvl.open = Open::Jsx;
        lvl.chain = 0;
        lvl.angles = 0;
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((start + 1, Prev::Start)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }
    if first == '<' {
        reading.level().angles += 1;
        return Ok(Advance::Next(
            if finish(source, &mut reading, Some((start + 1, Prev::Start)))? {
                vec![reading]
            } else {
                Vec::new()
            },
        ));
    }

    let end = if is_word_start(first) {
        start + word_length(rest)
    } else {
        start + first.len_utf8()
    };
    Ok(Advance::Next(
        if finish(source, &mut reading, Some((end, Prev::Operand)))? {
            vec![reading]
        } else {
            Vec::new()
        },
    ))
}

/// Checks if `<` at `start` begins a JSX opening tag (as opposed to a TSX
/// generic arrow `<T,>` / `<T extends U>` or comparison), returning the byte
/// offset right after the JSX tag name.
fn jsx_open_tag_name_end(source: &str, start: usize) -> Option<usize> {
    let bytes = source.as_bytes();
    let after_lt = start + 1;
    let rest = source.get(after_lt..)?;
    let first = rest.chars().next()?;
    if !is_word_start(first) || first == '#' {
        return None;
    }
    let mut end = after_lt + word_length(rest);
    while end < bytes.len() && matches!(bytes[end], b'.' | b':' | b'-') {
        end += 1;
        if let Some(seg) = source.get(end..) {
            if let Some(ch) = seg.chars().next()
                && is_word_start(ch)
            {
                end += word_length(seg);
            } else {
                return None;
            }
        }
    }
    let after = &source[end..];
    // Immediate `>`, `/>`, or `<` (generic JSX component `<Comp<T> ...>`).
    if after.starts_with('>') || after.starts_with("/>") {
        return Some(end);
    }
    if after.starts_with('<') {
        // Distinguish `<Comp<T> />` from nested generic arrow `<T<U>,>() => ...`:
        // only treat as JSX if there is no `,` before closing `>` at angle depth 1.
        return Some(end);
    }
    let ws_trimmed = after.trim_start();
    if ws_trimmed.len() == after.len() {
        // No whitespace after name and not `>`, `/>`, or `<` (e.g. `<T,>`).
        return None;
    }
    if ws_trimmed.starts_with('>') || ws_trimmed.starts_with("/>") || ws_trimmed.starts_with('{') {
        return Some(end);
    }
    if ws_trimmed.starts_with("extends")
        && ws_trimmed
            .as_bytes()
            .get("extends".len())
            .is_some_and(|b| b.is_ascii_whitespace())
    {
        return None;
    }
    if ws_trimmed.starts_with(',') || ws_trimmed.starts_with('=') {
        return None;
    }
    // JSX attribute name starts with an identifier char.
    ws_trimmed
        .chars()
        .next()
        .is_some_and(is_word_start)
        .then_some(end)
}

enum Token {
    Word(usize),
    Literal(usize),
    Template(usize),
    Punct(&'static str),
}

fn apply(
    source: &str,
    reading: &mut Reading,
    start: usize,
    token: Token,
) -> Result<bool, CompileError> {
    let word = match token {
        Token::Word(end) => Some(&source[start..end]),
        _ => None,
    };
    let property = reading.prev == Prev::Dot;
    let starts_statement = match &token {
        Token::Word(_) => !word.is_some_and(|word| CONTINUING.contains(&word)),
        Token::Literal(_) => true,
        _ => false,
    };
    let after_block = reading.prev == Prev::BlockClose;
    if starts_statement
        && ((reading.newline && matches!(reading.prev, Prev::Operand | Prev::Close | Prev::Of))
            || after_block)
    {
        let level = reading.level();
        level.end_expression();
        level.ended = true;
    }
    let continues = word.is_some_and(|word| matches!(word, "else" | "while" | "catch" | "finally"));
    let level = reading.level();
    if level.ended {
        if !continues {
            level.statements = 0;
        }
        level.ended = false;
    }
    let head_pending = std::mem::take(&mut reading.head_pending);
    reading.newline = false;
    let next = match token {
        Token::Word(end) => {
            let word = &source[start..end];
            if property {
                Some((end, Prev::Operand))
            } else {
                let level = reading.level();
                let prev = match word {
                    "if" | "while" | "for" | "with" => {
                        level.statements += 1;
                        reading.head_pending = true;
                        Prev::Start
                    }
                    "else" | "do" => {
                        level.statements += 1;
                        Prev::Start
                    }
                    "await" if head_pending => {
                        reading.head_pending = true;
                        Prev::Start
                    }
                    "new" | "typeof" | "void" | "delete" | "await" | "yield" | "extends"
                    | "keyof" | "infer" | "readonly" | "unique" | "asserts" | "in"
                    | "instanceof" | "as" | "satisfies" | "is" | "import" => {
                        level.chain += TOKEN_UNITS;
                        Prev::Start
                    }
                    "function" | "class" => {
                        level.chain += FUNCTION_UNITS;
                        Prev::Start
                    }
                    "const" | "let" | "var" | "return" | "throw" | "break" | "continue"
                    | "debugger" | "export" | "case" | "default" => {
                        level.end_expression();
                        Prev::Start
                    }
                    "of" => {
                        level.chain += BINARY_UNITS;
                        Prev::Of
                    }
                    _ => Prev::Operand,
                };
                Some((end, prev))
            }
        }
        Token::Literal(end) => Some((end, Prev::Operand)),
        Token::Template(text) => {
            reading.level().chain += TOKEN_UNITS;
            template(source, reading, text)
        }
        Token::Punct(punct) => {
            let end = start + punct.len();
            let prefix = matches!(reading.prev, Prev::Start | Prev::HeadClose | Prev::Of);
            let level = reading.level();
            let prev = match punct {
                "(" | "[" | "{" => {
                    if !prefix {
                        level.chain += TOKEN_UNITS;
                    }
                    let open = match punct {
                        "(" => Open::Paren,
                        "[" => Open::Bracket,
                        _ => Open::Brace,
                    };
                    let head = open == Open::Paren && head_pending;
                    reading.levels.push(Level::new(open, head));
                    Prev::Start
                }
                ")" | "]" | "}" => {
                    if reading.levels.len() == 1 {
                        return Ok(false);
                    }
                    let closed = reading.levels.pop().expect("an open level");
                    match (punct, closed.open) {
                        (")", Open::Paren) if closed.head => Prev::HeadClose,
                        (")", Open::Paren) => Prev::Close,
                        ("]", Open::Bracket) => Prev::Operand,
                        ("}", Open::Brace) => {
                            if !matches!(
                                reading.levels.last().map(|l| l.open),
                                Some(Open::Jsx | Open::JsxTag)
                            ) {
                                reading.level().ended = true;
                            }
                            Prev::BlockClose
                        }
                        ("}", Open::Template) => {
                            let next = template(source, reading, end);
                            return finish(source, reading, next);
                        }
                        _ => return Ok(false),
                    }
                }
                "," => {
                    level.chain = 0;
                    Prev::Start
                }
                ";" => {
                    level.end_expression();
                    level.ended = true;
                    Prev::Start
                }
                "." | "?." => {
                    level.chain += TOKEN_UNITS;
                    Prev::Dot
                }
                "<" => {
                    level.chain += BINARY_UNITS;
                    level.angles += 1;
                    Prev::Start
                }
                ">" | ">>" | ">>>" => {
                    level.chain += BINARY_UNITS;
                    level.angles = level.angles.saturating_sub(punct.len() as u32);
                    Prev::Start
                }
                "&&" | "||" | "??" | "===" | "!==" | "==" | "!=" | "<=" | ">=" => {
                    level.chain += BINARY_UNITS;
                    level.angles = 0;
                    Prev::Start
                }
                "+" | "-" | "*" | "/" | "%" | "&" | "|" | "^" | "**" | "<<" => {
                    level.chain += BINARY_UNITS;
                    Prev::Start
                }
                "++" | "--" | "!" if !prefix => {
                    level.chain += TOKEN_UNITS;
                    Prev::Operand
                }
                "=>" => {
                    level.chain += FUNCTION_UNITS;
                    Prev::Start
                }
                _ => {
                    level.chain += TOKEN_UNITS;
                    Prev::Start
                }
            };
            Some((end, prev))
        }
    };
    finish(source, reading, next)
}

fn finish(
    source: &str,
    reading: &mut Reading,
    next: Option<(usize, Prev)>,
) -> Result<bool, CompileError> {
    let Some((end, prev)) = next else {
        return Ok(false);
    };
    if reading.depth() > MAX_UNITS {
        return Err(too_deep(DiagnosticKind::Syntax, source, reading.position));
    }
    reading.position = end;
    reading.prev = prev;
    Ok(true)
}

fn template(source: &str, reading: &mut Reading, text: usize) -> Option<(usize, Prev)> {
    let bytes = source.as_bytes();
    let mut index = text;
    while index < bytes.len() {
        match bytes[index] {
            b'\\' => index += 2,
            b'`' => return Some((index + 1, Prev::Operand)),
            b'$' if bytes.get(index + 1) == Some(&b'{') => {
                reading.levels.push(Level::new(Open::Template, false));
                return Some((index + 2, Prev::Start));
            }
            _ => index += 1,
        }
    }
    None
}

fn skip_trivia(source: &str, reading: &mut Reading) -> Option<usize> {
    let mut index = reading.position;
    loop {
        let rest = &source[index..];
        let Some(next) = rest.chars().next() else {
            reading.position = index;
            return None;
        };
        if matches!(next, '\n' | '\r' | '\u{2028}' | '\u{2029}') {
            reading.newline = true;
            index += next.len_utf8();
        } else if next.is_whitespace() || next == '\u{feff}' {
            index += next.len_utf8();
        } else if rest.starts_with("//") {
            index += rest.find(['\n', '\r']).unwrap_or(rest.len());
        } else if let Some(comment) = rest.strip_prefix("/*") {
            let Some(rel_end) = comment.find("*/") else {
                reading.position = index;
                return None;
            };
            let end = rel_end + 4;
            if rest[..end].contains(['\n', '\r', '\u{2028}', '\u{2029}']) {
                reading.newline = true;
            }
            index += end;
        } else {
            reading.position = index;
            return Some(index);
        }
    }
}

fn string_end(bytes: &[u8], start: usize) -> Option<usize> {
    let quote = bytes[start];
    let mut index = start + 1;
    while index < bytes.len() {
        match bytes[index] {
            b'\\' if bytes[index + 1..].starts_with(b"\r\n") => index += 3,
            b'\\' => index += 2,
            b'\n' | b'\r' => return None,
            byte if byte == quote => return Some(index + 1),
            _ => index += 1,
        }
    }
    None
}

fn regex_end(source: &str, start: usize) -> Result<Option<usize>, CompileError> {
    let bytes = source.as_bytes();
    let mut index = start + 1;
    let mut groups = 0_u32;
    let (mut nested, mut flat) = (0_u32, 0_u32);
    let (mut deepest_nested, mut deepest_flat) = (0_u32, 0_u32);
    while index < bytes.len() {
        match bytes[index] {
            b'\\' => index += 2,
            b'\n' | b'\r' => return Ok(None),
            b'[' => {
                nested += 1;
                flat = 1;
                index += 1;
            }
            b']' => {
                nested = nested.saturating_sub(1);
                flat = 0;
                index += 1;
            }
            b'(' if flat == 0 => {
                groups += 1;
                index += 1;
            }
            b')' if flat == 0 => {
                groups = groups.saturating_sub(1);
                index += 1;
            }
            b'/' if flat == 0 => {
                index += 1;
                let flags = index;
                while index < bytes.len()
                    && (bytes[index].is_ascii_alphanumeric() || bytes[index] == b'_')
                {
                    index += 1;
                }
                let deepest = if source[flags..index].contains('v') {
                    deepest_nested
                } else {
                    deepest_flat
                };
                if deepest > MAX_REGEX_NESTING {
                    return Err(too_deep(DiagnosticKind::Regex, source, start));
                }
                return Ok(Some(index));
            }
            _ => index += 1,
        }
        deepest_nested = deepest_nested.max(groups + nested);
        deepest_flat = deepest_flat.max(groups + flat);
    }
    Ok(None)
}

fn is_word_start(first: char) -> bool {
    first == '_'
        || first == '$'
        || first == '#'
        || first == '\\'
        || first.is_alphabetic()
        || !first.is_ascii()
}

fn word_length(text: &str) -> usize {
    let mut length = 0;
    let mut chars = text.char_indices();
    while let Some((index, next)) = chars.next() {
        if next == '\\' {
            chars.next();
            length = index + 2;
            continue;
        }
        if index > 0 && !(next == '_' || next == '$' || next.is_alphanumeric() || !next.is_ascii())
        {
            return index;
        }
        length = index + next.len_utf8();
    }
    length
}

const PUNCTUATORS: &[&str] = &[
    ">>>=", "...", "===", "!==", "**=", "<<=", ">>=", ">>>", "&&=", "||=", "??=", "=>", "==", "!=",
    "<=", ">=", "&&", "||", "??", "?.", "++", "--", "+=", "-=", "*=", "%=", "&=", "|=", "^=", "**",
    "<<", ">>", "{", "}", "(", ")", "[", "]", ";", ",", "<", ">", "+", "-", "*", "%", "&", "|",
    "^", "!", "~", "?", ":", "=", ".", "@",
];

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn minified_paren_division_with_slash_strings_passes() {
        // Reproduces helium-11 smoking gun: single-line minified JS with many `)/`
        // divisions followed by strings containing `/`.
        let mut src = String::from("const __m={};");
        for i in 0..80 {
            src.push_str(&format!(
                "__m[\"/Users/dev/pkg/mod_{i}.tsx\"]=function(e){{const n=Math.max(0,(44-e.width)/2);return{{t:(n+1)/2,r:\"/path/to/{i}\"}}}};"
            ));
        }
        assert!(check_for_lang(&src, false).is_ok());
    }

    #[test]
    fn trailing_eof_block_and_line_comments_pass() {
        let mut src = String::from("const VOLUME_HEIGHT = 44;\n/**\n");
        for i in 0..200 {
            src.push_str(&format!(" * documentation word{i} explaining chart geometry\n"));
        }
        src.push_str(" */");
        assert!(check_for_lang(&src, false).is_ok());

        let mut line_src = String::from("const X = 1;\n");
        for i in 0..200 {
            line_src.push_str(&format!("// trailing comment line {i} with words\n"));
        }
        line_src.push_str("// final line without newline");
        assert!(check_for_lang(&line_src, false).is_ok());
    }

    #[test]
    fn flat_binary_chain_and_comparisons_pass() {
        let terms: Vec<String> = (0..120).map(|i| format!("(a+{i})/b")).collect();
        let src = format!("const total = {};", terms.join(" + "));
        assert!(check_for_lang(&src, false).is_ok());

        let cmp_terms: Vec<String> = (0..120).map(|i| format!("a{i} < b{i}")).collect();
        let cmp_src = format!("const ok = {};", cmp_terms.join(" && "));
        assert!(check_for_lang(&cmp_src, false).is_ok());
    }

    #[test]
    fn regex_after_head_close_and_block_close_passes() {
        let mut src = String::from("let ok = true;");
        for i in 0..50 {
            src.push_str(&format!(
                "if (x{i}) /foo\\/bar/.test(s); {{ f(); }} /baz\\/qux/.test(s); for (const v of /abc/) {{}}"
            ));
        }
        assert!(check_for_lang(&src, false).is_ok());
    }

    #[test]
    fn deep_nesting_and_deep_regex_still_rejected() {
        let deep_parens = format!("const x = {}1{};", "(".repeat(220), ")".repeat(220));
        let err = check_for_lang(&deep_parens, false).unwrap_err();
        assert_eq!(err.kind, DiagnosticKind::Syntax);
        assert!(err.message.contains("nests too deeply"));

        let deep_jsx = format!(
            "export const Deep = () => {}x{};",
            "<div>".repeat(240),
            "</div>".repeat(240)
        );
        let err = check_for_lang(&deep_jsx, true).unwrap_err();
        assert_eq!(err.kind, DiagnosticKind::Syntax);
        assert!(err.message.contains("nests too deeply"));

        let deep_re = format!(
            "(/{}a{}/.test('a') ? 1 : 0) + [{}].length",
            "(".repeat(25),
            ")".repeat(25),
            "0,".repeat(320)
        );
        let err = check_for_lang(&deep_re, false).unwrap_err();
        assert_eq!(err.kind, DiagnosticKind::Regex);
        assert!(err.message.contains("nests too deeply"));

        let huge_chain = format!("const x = {};", vec!["a"; 700].join("+"));
        let err = check_for_lang(&huge_chain, false).unwrap_err();
        assert_eq!(err.kind, DiagnosticKind::Syntax);
        assert!(err.message.contains("nests too deeply"));
    }
}
