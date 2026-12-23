//! Coarse, panic-safe C ABI wrapping pinned `oxc = 0.153.0` for `BJs/boxc`.
//!
//! Mirrors the exact compilation pipeline of `dXn.Dtcg`'s
//! `expressions/{compile,format}.rs`: nesting check, regex-aware parsing,
//! semantic early errors, static import / dynamic `import()` / internal freeze
//! scanning, stack-overflow `try`/`catch`/`finally` and iterator `return`
//! instrumentation, TypeScript stripping, and source-map generation.

mod nesting;

use std::{
    collections::BTreeSet,
    fmt::Write,
    panic::{AssertUnwindSafe, catch_unwind},
    path::Path,
};

use oxc::{
    allocator::Allocator,
    ast::ast::{
        ArrowFunctionBody, CatchClause, ExportAllDeclaration, ExportFromDeclaration, Expression,
        Function, ImportDeclaration, ImportExpression, MethodDefinition, MethodDefinitionKind,
        ObjectProperty, PropertyDefinition, PropertyKey, TryStatement,
    },
    ast_visit::{Visit, walk},
    codegen::{Codegen, CodegenOptions},
    diagnostics::OxcDiagnostic,
    parser::{ParseOptions, Parser},
    semantic::SemanticBuilder,
    span::{GetSpan, SourceType},
    syntax::{
        identifier::{is_identifier_part, is_identifier_start},
        scope::ScopeId,
    },
    transformer::{TransformOptions, Transformer, TypeScriptOptions},
};
use serde::Serialize;

const DEFAULT_FREEZE_MODULE: &str = "dxn.dtcg/freeze";
const FLAG_SOURCE_MAP: u32 = 1;
const FLAG_INSTRUMENT_STACK_CHECKS: u32 = 2;

const RESERVED: &[&str] = &[
    "arguments",
    "await",
    "break",
    "case",
    "catch",
    "class",
    "const",
    "continue",
    "debugger",
    "default",
    "delete",
    "do",
    "else",
    "enum",
    "eval",
    "export",
    "extends",
    "false",
    "finally",
    "for",
    "function",
    "if",
    "implements",
    "import",
    "in",
    "instanceof",
    "interface",
    "let",
    "new",
    "null",
    "package",
    "private",
    "protected",
    "public",
    "return",
    "static",
    "super",
    "switch",
    "this",
    "throw",
    "true",
    "try",
    "typeof",
    "var",
    "void",
    "while",
    "with",
    "yield",
];

/// Opaque heap buffer returned across the C ABI; freed via `boxc_free_buf`.
pub struct BoxcBuf(Vec<u8>);

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum DiagnosticKind {
    Syntax,
    Semantic,
    TypeStrip,
    Regex,
    HostError,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct Position {
    pub(crate) line: u32,
    pub(crate) column: u32,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub(crate) struct CompileError {
    pub(crate) kind: DiagnosticKind,
    pub(crate) message: String,
    pub(crate) position: Option<Position>,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum Language {
    JavaScript,
    TypeScript,
}

struct CompileOptions<'a> {
    source_map: bool,
    instrument_stack_checks: bool,
    freeze_specifier: &'a str,
}

#[derive(Serialize)]
struct ErrorPayload {
    kind: DiagnosticKind,
    message: String,
    line: Option<u32>,
    column: Option<u32>,
}

#[derive(Serialize)]
struct ErrorEnvelope {
    ok: bool,
    error: ErrorPayload,
}

#[derive(Clone, Copy, Serialize)]
struct SourceMappingPayload {
    gen_line: u32,
    gen_col: u32,
    src_line: u32,
    src_col: u32,
}

#[derive(Clone, Copy, Serialize)]
struct TextInsertionPayload {
    line: u32,
    col: u32,
    len: u32,
}

#[derive(Serialize)]
struct CompileSuccessEnvelope {
    ok: bool,
    code: String,
    imports: Vec<String>,
    top_level: Vec<String>,
    root_names: Vec<String>,
    insertions: Vec<TextInsertionPayload>,
    mappings: Vec<SourceMappingPayload>,
}

fn into_buf(bytes: Vec<u8>) -> *mut BoxcBuf {
    Box::into_raw(Box::new(BoxcBuf(bytes)))
}

fn error_buf(error: CompileError) -> *mut BoxcBuf {
    let payload = ErrorEnvelope {
        ok: false,
        error: ErrorPayload {
            kind: error.kind,
            message: error.message,
            line: error.position.map(|p| p.line),
            column: error.position.map(|p| p.column),
        },
    };
    let json = serde_json::to_vec(&payload).unwrap_or_else(|_| {
        br#"{"ok":false,"error":{"kind":"host_error","message":"failed to serialize diagnostic","line":null,"column":null}}"#.to_vec()
    });
    into_buf(json)
}

fn host_error(message: impl Into<String>) -> CompileError {
    CompileError {
        kind: DiagnosticKind::HostError,
        message: message.into(),
        position: None,
    }
}

/// SAFETY: Caller must pass either `(null, 0)` or a valid readable slice of
/// `len` bytes.
unsafe fn slice_to_str<'a>(ptr: *const u8, len: usize) -> Result<&'a str, CompileError> {
    if len == 0 {
        return Ok("");
    }
    if ptr.is_null() {
        return Err(host_error("null pointer with non-zero length"));
    }
    let bytes = unsafe { std::slice::from_raw_parts(ptr, len) };
    std::str::from_utf8(bytes).map_err(|_| host_error("input is not valid UTF-8"))
}

fn parse_lang(lang: u32) -> Result<Language, CompileError> {
    match lang {
        0 => Ok(Language::JavaScript),
        1 => Ok(Language::TypeScript),
        _ => Err(host_error(format!("invalid source language tag: {lang}"))),
    }
}

fn is_bindable_identifier(name: &str) -> bool {
    let mut chars = name.chars();
    let valid = chars.next().is_some_and(is_identifier_start) && chars.all(is_identifier_part);
    valid && !RESERVED.contains(&name)
}

fn parse_options() -> ParseOptions {
    ParseOptions {
        parse_regular_expression: true,
        ..ParseOptions::default()
    }
}

fn is_regex_message(msg: &str) -> bool {
    let lower = msg.to_ascii_lowercase();
    lower.contains("regular expression")
        || lower.contains("regexp")
        || lower.contains("capture group")
        || lower.contains("character class")
        || lower.contains("unicode property")
}

fn diagnostic(default_kind: DiagnosticKind, source: &str, error: &OxcDiagnostic) -> CompileError {
    let kind = if default_kind != DiagnosticKind::TypeStrip && is_regex_message(&error.message) {
        DiagnosticKind::Regex
    } else {
        default_kind
    };
    CompileError {
        kind,
        message: format!("SyntaxError: {}", error.message),
        position: error
            .labels
            .iter()
            .find(|label| label.primary())
            .or(error.labels.last())
            .map(|label| position_at(source, label.offset() as usize)),
    }
}

/// The 1-based line and character column of a byte offset.
pub(crate) fn position_at(source: &str, offset: usize) -> Position {
    let offset = offset.min(source.len());
    let before = &source[..source.floor_char_boundary(offset)];
    let line_start = before.rfind('\n').map_or(0, |index| index + 1);
    Position {
        line: u32::try_from(before.matches('\n').count() + 1).unwrap_or(u32::MAX),
        column: u32::try_from(before[line_start..].chars().count() + 1).unwrap_or(u32::MAX),
    }
}

fn check_expression_impl(source: &str, language: Language) -> Result<(), CompileError> {
    nesting::check(source)?;
    let allocator = Allocator::default();
    let source_type = match language {
        Language::JavaScript => SourceType::mjs(),
        Language::TypeScript => SourceType::ts(),
    };
    Parser::new(&allocator, source, source_type)
        .with_options(parse_options())
        .parse_expression()
        .map(|_| ())
        .map_err(|errors| {
            errors.into_iter().next().map_or_else(
                || CompileError {
                    kind: DiagnosticKind::Syntax,
                    message: "SyntaxError: invalid expression".into(),
                    position: None,
                },
                |error| diagnostic(DiagnosticKind::Syntax, source, &error),
            )
        })
}

struct CompiledInner {
    code: String,
    imports: Vec<String>,
    top_level: Vec<String>,
    root_names: Vec<String>,
    insertions: Vec<TextInsertionPayload>,
    mappings: Vec<SourceMappingPayload>,
}

fn compile_impl(
    source: &str,
    language: Language,
    options: &CompileOptions<'_>,
) -> Result<CompiledInner, CompileError> {
    let allocator = Allocator::default();
    let source_type = match language {
        Language::JavaScript => SourceType::mjs(),
        Language::TypeScript => SourceType::ts(),
    };
    nesting::check(source)?;
    let parsed = Parser::new(&allocator, source, source_type)
        .with_options(parse_options())
        .parse();
    if let Some(error) = parsed.diagnostics.into_iter().next() {
        return Err(diagnostic(DiagnosticKind::Syntax, source, &error));
    }
    let mut program = parsed.program;
    let semantic = SemanticBuilder::new()
        .with_check_syntax_error(true)
        .with_enum_eval(true)
        .build(&program);
    if let Some(error) = semantic.diagnostics.errors().next() {
        return Err(diagnostic(DiagnosticKind::Semantic, source, error));
    }
    let mut scan = ImportScan::new(options.freeze_specifier);
    scan.visit_program(&program);
    if let Some(offset) = scan.internal {
        return Err(CompileError {
            kind: DiagnosticKind::Semantic,
            message: format!("unknown module `{}`", options.freeze_specifier),
            position: Some(position_at(source, offset)),
        });
    }
    if let Some(offset) = scan.dynamic {
        return Err(CompileError {
            kind: DiagnosticKind::Semantic,
            message: "dynamic `import()` is not available in expressions; use static imports"
                .into(),
            position: Some(position_at(source, offset)),
        });
    }
    if language == Language::JavaScript {
        let scoping = semantic.semantic.scoping();
        let root = scoping.root_scope_id();
        let mut top_level = Vec::new();
        let mut root_names = BTreeSet::new();
        for (name, symbol) in scoping.get_bindings(root) {
            let name = name.as_str();
            root_names.insert(name.to_owned());
            if !scoping.symbol_flags(*symbol).is_import() && is_bindable_identifier(name) {
                top_level.push((scoping.symbol_span(*symbol).start, name.to_owned()));
            }
        }
        root_names.extend(
            scoping
                .root_unresolved_references()
                .keys()
                .map(|name| name.as_str().to_owned()),
        );
        top_level.sort();

        if !options.instrument_stack_checks {
            return Ok(CompiledInner {
                code: source.to_owned(),
                imports: scan.specifiers,
                top_level: top_level.into_iter().map(|(_, name)| name).collect(),
                root_names: root_names.into_iter().collect(),
                insertions: Vec::new(),
                mappings: Vec::new(),
            });
        }

        let mut instrumented = Scan::default();
        instrumented.visit_program(&program);
        let mut taken = root_names.clone();
        taken.extend(scoping.symbol_names().map(str::to_owned));
        let comments = program
            .comments
            .iter()
            .map(|comment| (comment.span.start as usize, comment.span.end as usize))
            .collect::<Vec<_>>();
        let passed = instrumented
            .returns
            .iter()
            .map(|body| match *body {
                ReturnBody::Block(_, _, Some(scope), (from, to)) => scoping
                    .get_bindings(scope)
                    .iter()
                    .filter(|(_, symbol)| {
                        let declared = scoping.symbol_span(**symbol);
                        (from..to).contains(&declared.start)
                            && !scoping.symbol_redeclarations(**symbol).is_empty()
                    })
                    .map(|(name, _)| name.as_str().to_owned())
                    .collect(),
                _ => Vec::new(),
            })
            .collect::<Vec<Vec<String>>>();
        let (code, insertions, check) = instrument(
            source,
            &instrumented,
            &passed,
            &comments,
            &taken,
            options.freeze_specifier,
        );
        root_names.extend(check);
        return Ok(CompiledInner {
            code,
            imports: scan.specifiers,
            top_level: top_level.into_iter().map(|(_, name)| name).collect(),
            root_names: root_names.into_iter().collect(),
            insertions,
            mappings: Vec::new(),
        });
    }

    let scoping = semantic.semantic.into_scoping();
    let transform_options = TransformOptions {
        typescript: TypeScriptOptions {
            only_remove_type_imports: true,
            ..TypeScriptOptions::default()
        },
        ..TransformOptions::default()
    };
    let transformed = Transformer::new(&allocator, Path::new("expression.ts"), &transform_options)
        .build_with_scoping(scoping, &mut program);
    if let Some(error) = transformed.diagnostics.into_iter().next() {
        return Err(diagnostic(DiagnosticKind::TypeStrip, source, &error));
    }
    let codegen_options = CodegenOptions {
        source_map_path: options.source_map.then(|| "expression.ts".into()),
        ..CodegenOptions::default()
    };
    let generated = Codegen::new().with_options(codegen_options).build(&program);
    let mut mappings = if options.source_map {
        generated
            .map
            .map(|map| {
                map.get_tokens()
                    .map(|token| SourceMappingPayload {
                        gen_line: token.get_dst_line(),
                        gen_col: token.get_dst_col(),
                        src_line: token.get_src_line(),
                        src_col: token.get_src_col(),
                    })
                    .collect::<Vec<_>>()
            })
            .unwrap_or_default()
    } else {
        Vec::new()
    };
    mappings.sort_by_key(|m| (m.gen_line, m.gen_col));
    let javascript = compile_impl(&generated.code, Language::JavaScript, options)?;
    Ok(CompiledInner {
        code: javascript.code,
        imports: javascript.imports,
        top_level: javascript.top_level,
        root_names: javascript.root_names,
        insertions: javascript.insertions,
        mappings,
    })
}

fn validate_dts_impl(source: &str) -> Result<(), CompileError> {
    nesting::check(source)?;
    let allocator = Allocator::default();
    let parsed = Parser::new(&allocator, source, SourceType::d_ts())
        .with_options(parse_options())
        .parse();
    if let Some(error) = parsed.diagnostics.into_iter().next() {
        return Err(diagnostic(DiagnosticKind::TypeStrip, source, &error));
    }
    Ok(())
}

struct Try {
    start: usize,
    end: usize,
    catch: Option<(usize, usize)>,
    finally: Option<usize>,
}

enum ReturnBody {
    Block(usize, usize, Option<ScopeId>, (u32, u32)),
    Expression(usize, usize),
}

#[derive(Default)]
struct Scan {
    tries: Vec<Try>,
    returns: Vec<ReturnBody>,
}

impl Scan {
    fn return_method(&mut self, key: &PropertyKey<'_>, value: &Expression<'_>) {
        if key.static_name().as_deref() != Some("return") {
            return;
        }
        match value {
            Expression::FunctionExpression(function) => self.function(function),
            Expression::ArrowFunctionExpression(arrow) if !arrow.r#async => {
                let span = arrow.body.span();
                self.returns.push(match arrow.body {
                    ArrowFunctionBody::FunctionBody(_) => ReturnBody::Block(
                        span.start as usize,
                        span.end as usize,
                        arrow.scope_id.get(),
                        (arrow.params.span.start, arrow.params.span.end),
                    ),
                    _ => ReturnBody::Expression(span.start as usize, span.end as usize),
                });
            }
            _ => {}
        }
    }

    fn function(&mut self, function: &Function<'_>) {
        if !function.r#async
            && !function.generator
            && let Some(body) = &function.body
        {
            self.returns.push(ReturnBody::Block(
                body.span.start as usize,
                body.span.end as usize,
                function.scope_id.get(),
                (function.params.span.start, function.params.span.end),
            ));
        }
    }
}

impl<'a> Visit<'a> for Scan {
    fn visit_try_statement(&mut self, it: &TryStatement<'a>) {
        self.tries.push(Try {
            start: it.span.start as usize,
            end: it.span.end as usize,
            catch: it.handler.as_deref().map(|handler: &CatchClause<'a>| {
                (handler.span.start as usize, handler.span.end as usize)
            }),
            finally: it.finalizer.as_ref().map(|block| block.span.start as usize),
        });
        walk::walk_try_statement(self, it);
    }

    fn visit_object_property(&mut self, it: &ObjectProperty<'a>) {
        self.return_method(&it.key, &it.value);
        walk::walk_object_property(self, it);
    }

    fn visit_method_definition(&mut self, it: &MethodDefinition<'a>) {
        if it.kind == MethodDefinitionKind::Method
            && it.key.static_name().as_deref() == Some("return")
        {
            self.function(&it.value);
        }
        walk::walk_method_definition(self, it);
    }

    fn visit_property_definition(&mut self, it: &PropertyDefinition<'a>) {
        if let Some(value) = &it.value {
            self.return_method(&it.key, value);
        }
        walk::walk_property_definition(self, it);
    }
}

struct Edit {
    offset: usize,
    opening: bool,
    start: usize,
    end: usize,
    text: String,
}

impl Edit {
    fn order(&self) -> (usize, bool, usize, usize) {
        if self.opening {
            (self.offset, true, self.start, usize::MAX - self.end)
        } else {
            (self.offset, false, usize::MAX - self.start, 0)
        }
    }
}

fn instrument(
    source: &str,
    scan: &Scan,
    passed: &[Vec<String>],
    comments: &[(usize, usize)],
    taken: &BTreeSet<String>,
    freeze_specifier: &str,
) -> (String, Vec<TextInsertionPayload>, Option<String>) {
    if scan.tries.is_empty() && scan.returns.is_empty() {
        return (source.to_owned(), Vec::new(), None);
    }
    let fresh = |base: &str| {
        let mut name = base.to_owned();
        let mut suffix = 0;
        while taken.contains(&name) {
            suffix += 1;
            name = format!("{base}{suffix}");
        }
        name
    };
    let check = fresh("__dxn_dtcg_check");
    let checked = fresh("__dxn_dtcg_checked");
    let caught = fresh("__dxn_dtcg_caught");
    let rethrow = format!("catch ({caught}) {{ {check}({caught}); throw {caught}; }}");
    let mut edits = Vec::new();
    let mut edit = |offset: usize, opening: bool, (start, end): (usize, usize), text: String| {
        edits.push(Edit {
            offset,
            opening,
            start,
            end,
            text,
        });
    };
    for statement in &scan.tries {
        if let Some((start, end)) = statement.catch {
            edit(
                start + "catch".len(),
                true,
                (start, end),
                format!(" ({caught}) {{ {check}({caught}); try {{ throw {caught}; }} catch"),
            );
            edit(end, false, (start, end), " }".to_owned());
        }
        if let Some(block) = statement.finally {
            let keyword = finally_keyword(source, statement.start, block, comments);
            let span = (statement.start, statement.end);
            if statement.catch.is_some() {
                edit(statement.start, true, span, "try { ".to_owned());
                edit(keyword, false, span, format!("}} {rethrow} "));
            } else {
                edit(keyword, false, span, format!("{rethrow} "));
            }
        }
    }
    for (body, names) in scan.returns.iter().zip(passed) {
        match *body {
            ReturnBody::Block(start, end, ..) if end - start <= 2 => {}
            ReturnBody::Block(start, end, ..) => {
                let names = names.join(", ");
                let arguments = if names.is_empty() {
                    String::new()
                } else {
                    format!(", {names}")
                };
                edit(
                    start + 1,
                    true,
                    (start, end),
                    format!(" return {checked}(({names}) => {{"),
                );
                edit(end - 1, false, (start, end), format!("}}{arguments}); "));
            }
            ReturnBody::Expression(start, end) => {
                edit(
                    start,
                    true,
                    (start, end),
                    format!("{{ return {checked}(() => ("),
                );
                edit(end, false, (start, end), ")); }".to_owned());
            }
        }
    }
    edits.sort_by_key(Edit::order);
    let mut code = String::with_capacity(source.len() + edits.len() * 48);
    let mut offsets = Vec::with_capacity(edits.len());
    let mut copied = 0;
    for edit in &edits {
        code.push_str(&source[copied..edit.offset]);
        copied = edit.offset;
        offsets.push((code.len(), edit.text.chars().count()));
        code.push_str(&edit.text);
    }
    code.push_str(&source[copied..]);
    let insertions = offsets
        .into_iter()
        .map(|(offset, char_len)| {
            let position = position_at(&code, offset);
            // bjs.TextInsertion uses 0-based line/column and character length.
            TextInsertionPayload {
                line: position.line.saturating_sub(1),
                col: position.column.saturating_sub(1),
                len: u32::try_from(char_len).unwrap_or(u32::MAX),
            }
        })
        .collect();
    let _ = write!(
        code,
        "\n;import {{ check as {check}, checked as {checked} }} from {};\n",
        serde_json::Value::from(freeze_specifier)
    );
    (code, insertions, Some(check))
}

fn finally_keyword(source: &str, start: usize, block: usize, comments: &[(usize, usize)]) -> usize {
    let mut end = block;
    while let Some(found) = source[start..end].rfind("finally") {
        let offset = start + found;
        if !comments
            .iter()
            .any(|(from, to)| (*from..*to).contains(&offset))
        {
            return offset;
        }
        end = offset;
    }
    block
}

struct ImportScan<'a> {
    freeze_specifier: &'a str,
    specifiers: Vec<String>,
    dynamic: Option<usize>,
    internal: Option<usize>,
}

impl<'a> ImportScan<'a> {
    fn new(freeze_specifier: &'a str) -> Self {
        Self {
            freeze_specifier,
            specifiers: Vec::new(),
            dynamic: None,
            internal: None,
        }
    }

    fn add(&mut self, specifier: &str, offset: u32) {
        if specifier == self.freeze_specifier {
            self.internal.get_or_insert(offset as usize);
        }
        self.specifiers.push(specifier.to_owned());
    }
}

impl<'a> Visit<'a> for ImportScan<'_> {
    fn visit_import_declaration(&mut self, it: &ImportDeclaration<'a>) {
        self.add(&it.source.value, it.source.span.start);
    }

    fn visit_export_from_declaration(&mut self, it: &ExportFromDeclaration<'a>) {
        self.add(&it.source.value, it.source.span.start);
    }

    fn visit_export_all_declaration(&mut self, it: &ExportAllDeclaration<'a>) {
        self.add(&it.source.value, it.source.span.start);
    }

    fn visit_import_expression(&mut self, it: &ImportExpression<'a>) {
        self.dynamic.get_or_insert(it.span.start as usize);
        walk::walk_import_expression(self, it);
    }
}

/// Checks that `src` is a single JS (`lang = 0`) or TS (`lang = 1`) expression.
/// Returns null on success or a JSON diagnostic buffer to free with `boxc_free_buf`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_check_expression(
    src_ptr: *const u8,
    src_len: usize,
    lang: u32,
) -> *mut BoxcBuf {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let source = unsafe { slice_to_str(src_ptr, src_len) }?;
        let language = parse_lang(lang)?;
        check_expression_impl(source, language)
    }));
    match result {
        Ok(Ok(())) => std::ptr::null_mut(),
        Ok(Err(error)) => error_buf(error),
        Err(_) => error_buf(host_error("the expression could not be compiled")),
    }
}

/// Compiles a JS (`lang = 0`) or TS (`lang = 1`) ES module and returns a JSON
/// envelope buffer to free with `boxc_free_buf`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_compile_module(
    src_ptr: *const u8,
    src_len: usize,
    lang: u32,
    flags: u32,
    freeze_ptr: *const u8,
    freeze_len: usize,
) -> *mut BoxcBuf {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let source = unsafe { slice_to_str(src_ptr, src_len) }?;
        let language = parse_lang(lang)?;
        let freeze_raw = unsafe { slice_to_str(freeze_ptr, freeze_len) }?;
        let freeze_specifier = if freeze_raw.is_empty() {
            DEFAULT_FREEZE_MODULE
        } else {
            freeze_raw
        };
        let options = CompileOptions {
            source_map: (flags & FLAG_SOURCE_MAP) != 0,
            instrument_stack_checks: (flags & FLAG_INSTRUMENT_STACK_CHECKS) != 0,
            freeze_specifier,
        };
        compile_impl(source, language, &options)
    }));
    match result {
        Ok(Ok(compiled)) => {
            let envelope = CompileSuccessEnvelope {
                ok: true,
                code: compiled.code,
                imports: compiled.imports,
                top_level: compiled.top_level,
                root_names: compiled.root_names,
                insertions: compiled.insertions,
                mappings: compiled.mappings,
            };
            match serde_json::to_vec(&envelope) {
                Ok(bytes) => into_buf(bytes),
                Err(_) => error_buf(host_error("failed to serialize compiled output")),
            }
        }
        Ok(Err(error)) => error_buf(error),
        Err(_) => error_buf(host_error("the source could not be compiled")),
    }
}

/// Returns `1` if `name` is a valid ECMAScript IdentifierName (Unicode
/// ID_Start / `$` / `_`, then ID_Continue / `$` / ZWNJ / ZWJ), else `0`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_is_valid_identifier(name_ptr: *const u8, name_len: usize) -> u32 {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let Ok(name) = (unsafe { slice_to_str(name_ptr, name_len) }) else {
            return 0;
        };
        let mut chars = name.chars();
        if chars.next().is_some_and(is_identifier_start) && chars.all(is_identifier_part) {
            1
        } else {
            0
        }
    }));
    result.unwrap_or(0)
}

/// Parses and validates a TypeScript `.d.ts` declaration source.
/// Returns null on success or a JSON diagnostic buffer to free with `boxc_free_buf`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_validate_dts(src_ptr: *const u8, src_len: usize) -> *mut BoxcBuf {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let source = unsafe { slice_to_str(src_ptr, src_len) }?;
        validate_dts_impl(source)
    }));
    match result {
        Ok(Ok(())) => std::ptr::null_mut(),
        Ok(Err(error)) => error_buf(error),
        Err(_) => error_buf(host_error("the declaration source could not be validated")),
    }
}

/// Returns the byte length of `buf`, or `0` if null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_buf_len(buf: *const BoxcBuf) -> usize {
    let result = catch_unwind(AssertUnwindSafe(|| {
        if buf.is_null() {
            0
        } else {
            unsafe { (*buf).0.len() }
        }
    }));
    result.unwrap_or(0)
}

/// Copies up to `dst_len` bytes from `buf` into `dst_ptr` and returns the
/// number of bytes copied.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_buf_copy(
    buf: *const BoxcBuf,
    dst_ptr: *mut u8,
    dst_len: usize,
) -> usize {
    let result = catch_unwind(AssertUnwindSafe(|| {
        if buf.is_null() || dst_ptr.is_null() || dst_len == 0 {
            return 0;
        }
        let src = unsafe { &(*buf).0 };
        let count = src.len().min(dst_len);
        unsafe {
            std::ptr::copy_nonoverlapping(src.as_ptr(), dst_ptr, count);
        }
        count
    }));
    result.unwrap_or(0)
}

/// Frees a buffer previously returned by `boxc_*`. Null pointers are ignored.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn boxc_free_buf(buf: *mut BoxcBuf) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !buf.is_null() {
            unsafe {
                drop(Box::from_raw(buf));
            }
        }
    }));
}
