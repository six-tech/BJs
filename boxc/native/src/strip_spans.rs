//! Space-preserving TypeScript/TSX span stripping via OXC 0.153.0.
//!
//! Replaces removed TypeScript-only byte spans with ASCII `' '` while preserving
//! every `\n` and `\r` so retained JavaScript tokens keep 1:1 line and column
//! coordinates with authored source.

use oxc::{
    allocator::Allocator,
    ast::ast::{
        ArrowFunctionExpression, Class, ExportAllDeclaration, ExportNamedDeclaration, Expression,
        FormalParameter, Function, ImportDeclaration, ImportDeclarationSpecifier, MethodDefinition,
        PropertyDefinition, Statement, TSAsExpression, TSEnumDeclaration,
        TSImportEqualsDeclaration, TSIndexSignature, TSInterfaceDeclaration,
        TSNonNullExpression, TSSatisfiesExpression, TSTypeAliasDeclaration, TSTypeAnnotation,
        TSTypeAssertion, TSTypeParameterDeclaration, TSTypeParameterInstantiation,
        VariableDeclaration, VariableDeclarator,
    },
    ast_visit::{Visit, walk},
    parser::Parser,
    span::{GetSpan, Span},
};

use crate::{CompileError, DiagnosticKind, Language, diagnostic, parse_options, position_at};

const WRAP_PREFIX: &str = "(async () => {";
const WRAP_SUFFIX: &str = "\n})()";

/// Strips TypeScript-only syntax by blanking removed spans with `' '` while
/// preserving every `\n` and `\r`.
pub(crate) fn strip_types_preserve_spans(
    source: &str,
    language: Language,
    wrap_async_iife: bool,
    filename: Option<&str>,
) -> Result<String, CompileError> {
    crate::nesting::check_for_lang(source, language.is_jsx())?;
    let wrapped = if wrap_async_iife {
        format!("{WRAP_PREFIX}{source}{WRAP_SUFFIX}")
    } else {
        source.to_owned()
    };
    let prefix_len = if wrap_async_iife {
        WRAP_PREFIX.len()
    } else {
        0
    };
    let allocator = Allocator::default();
    let source_type = language.source_type();
    let parsed = Parser::new(&allocator, &wrapped, source_type)
        .with_options(parse_options())
        .parse();

    if let Some(error) = parsed.diagnostics.into_iter().next() {
        let mut diag = diagnostic(DiagnosticKind::Syntax, &wrapped, &error);
        if wrap_async_iife {
            let raw_offset = error
                .labels
                .iter()
                .find(|l| l.primary())
                .or(error.labels.last())
                .map(|l| l.offset() as usize)
                .unwrap_or(prefix_len);
            let src_offset = raw_offset.saturating_sub(prefix_len).min(source.len());
            diag.position = Some(position_at(source, src_offset));
        }
        return Err(diag);
    }

    let mut stripper = TypeStripper {
        src: wrapped.as_bytes(),
        removals: Vec::new(),
        unsupported: None,
    };
    stripper.visit_program(&parsed.program);

    if let Some((offset, msg, hint)) = stripper.unsupported {
        let src_offset = offset.saturating_sub(prefix_len).min(source.len());
        let pos = position_at(source, src_offset);
        let prefix = filename.map_or_else(String::new, |name| format!("{name}:"));
        return Err(CompileError {
            kind: DiagnosticKind::TypeStrip,
            message: format!("{prefix}{}:{}: {msg}. Hint: {hint}", pos.line, pos.column),
            position: Some(pos),
        });
    }

    let removals = stripper.removals;
    let mut bytes = wrapped.into_bytes();
    for (start, end) in removals {
        let s = start.min(bytes.len());
        let e = end.min(bytes.len());
        for byte in &mut bytes[s..e] {
            if *byte != b'\n' && *byte != b'\r' {
                *byte = b' ';
            }
        }
    }

    String::from_utf8(bytes).map_err(|err| CompileError {
        kind: DiagnosticKind::TypeStrip,
        message: format!("invalid UTF-8 after span-preserving type stripping: {err}"),
        position: None,
    })
}

struct TypeStripper<'s> {
    src: &'s [u8],
    removals: Vec<(usize, usize)>,
    unsupported: Option<(usize, String, String)>,
}

impl TypeStripper<'_> {
    fn blank(&mut self, span: Span) {
        self.removals.push((span.start as usize, span.end as usize));
    }

    fn blank_range(&mut self, start: usize, end: usize) {
        if start < end {
            self.removals.push((start, end));
        }
    }

    fn fail(&mut self, offset: u32, msg: impl Into<String>, hint: impl Into<String>) {
        if self.unsupported.is_none() {
            self.unsupported = Some((offset as usize, msg.into(), hint.into()));
        }
    }

    fn strip_function_header(&mut self, f: &Function<'_>) -> bool {
        if f.declare || f.body.is_none() {
            self.blank(f.span);
            return true;
        }
        if let Some(this_param) = &f.this_param {
            let mut end = this_param.span.end as usize;
            if let Some(comma) = self.find_byte_after(end, f.params.span.end as usize, b',') {
                end = comma + 1;
            }
            self.blank_range(this_param.span.start as usize, end);
        }
        false
    }

    fn find_keyword_before(&self, before_offset: usize, keyword: &[u8]) -> Option<usize> {
        let end = self.skip_ws_and_comments_back(before_offset);
        if end >= keyword.len() && &self.src[end - keyword.len()..end] == keyword {
            let start = end - keyword.len();
            let boundary_ok = start == 0 || !is_ident_byte(self.src[start - 1]);
            if boundary_ok {
                return Some(start);
            }
        }
        None
    }

    fn find_byte_before(&self, before_offset: usize, ch: u8) -> Option<usize> {
        let end = self.skip_ws_and_comments_back(before_offset);
        if end > 0 && self.src[end - 1] == ch {
            Some(end - 1)
        } else {
            None
        }
    }

    fn find_byte_after(&self, from_offset: usize, limit: usize, ch: u8) -> Option<usize> {
        let pos = self.skip_ws_and_comments_fwd(from_offset, limit);
        if pos < limit && self.src[pos] == ch {
            Some(pos)
        } else {
            None
        }
    }

    fn blank_ts_modifiers_in(&mut self, start: usize, end: usize) {
        let mut pos = start;
        let limit = end.min(self.src.len());
        while pos < limit {
            pos = self.skip_ws_and_comments_fwd(pos, limit);
            if pos >= limit {
                break;
            }
            if !is_ident_start(self.src[pos]) {
                pos += 1;
                continue;
            }
            let word_start = pos;
            while pos < limit && is_ident_byte(self.src[pos]) {
                pos += 1;
            }
            let word = &self.src[word_start..pos];
            if matches!(
                word,
                b"public" | b"private" | b"protected" | b"readonly" | b"override" | b"abstract"
            ) {
                self.blank_range(word_start, pos);
            }
        }
    }

    fn skip_ws_and_comments_fwd(&self, mut pos: usize, limit: usize) -> usize {
        let limit = limit.min(self.src.len());
        while pos < limit {
            let b = self.src[pos];
            if b.is_ascii_whitespace() {
                pos += 1;
                continue;
            }
            if b == b'/' && pos + 1 < limit {
                if self.src[pos + 1] == b'/' {
                    pos += 2;
                    while pos < limit && self.src[pos] != b'\n' {
                        pos += 1;
                    }
                    continue;
                }
                if self.src[pos + 1] == b'*' {
                    pos += 2;
                    while pos + 1 < limit && !(self.src[pos] == b'*' && self.src[pos + 1] == b'/') {
                        pos += 1;
                    }
                    pos = (pos + 2).min(limit);
                    continue;
                }
            }
            break;
        }
        pos
    }

    fn skip_ws_and_comments_back(&self, mut pos: usize) -> usize {
        pos = pos.min(self.src.len());
        loop {
            while pos > 0 && self.src[pos - 1].is_ascii_whitespace() {
                pos -= 1;
            }
            if pos >= 2 && self.src[pos - 2] == b'*' && self.src[pos - 1] == b'/' {
                pos -= 2;
                while pos >= 2 && !(self.src[pos - 2] == b'/' && self.src[pos - 1] == b'*') {
                    pos -= 1;
                }
                pos = pos.saturating_sub(2);
                continue;
            }
            break;
        }
        pos
    }
}

fn is_ident_start(b: u8) -> bool {
    b.is_ascii_alphabetic() || b == b'_' || b == b'$'
}

fn is_ident_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_' || b == b'$'
}

impl<'a> Visit<'a> for TypeStripper<'_> {
    fn visit_statement(&mut self, it: &Statement<'a>) {
        match it {
            Statement::TSTypeAliasDeclaration(d) => {
                self.blank(d.span);
                return;
            }
            Statement::TSInterfaceDeclaration(d) => {
                self.blank(d.span);
                return;
            }
            Statement::TSEnumDeclaration(d) => {
                if d.declare {
                    self.blank(d.span);
                } else {
                    self.fail(
                        d.span.start,
                        "TypeScript `enum` declarations are not supported in type-stripped scripts",
                        "Use `const Name = { ... } as const` instead of `enum`.",
                    );
                }
                return;
            }
            Statement::FunctionDeclaration(f) if self.strip_function_header(f) => {
                return;
            }
            _ => {}
        }
        walk::walk_statement(self, it);
    }

    fn visit_expression(&mut self, it: &Expression<'a>) {
        if let Expression::FunctionExpression(f) = it
            && self.strip_function_header(f)
        {
            return;
        }
        walk::walk_expression(self, it);
    }

    fn visit_ts_type_alias_declaration(&mut self, it: &TSTypeAliasDeclaration<'a>) {
        self.blank(it.span);
    }

    fn visit_ts_interface_declaration(&mut self, it: &TSInterfaceDeclaration<'a>) {
        self.blank(it.span);
    }

    fn visit_ts_enum_declaration(&mut self, it: &TSEnumDeclaration<'a>) {
        if it.declare {
            self.blank(it.span);
        } else {
            self.fail(
                it.span.start,
                "TypeScript `enum` declarations are not supported in type-stripped scripts",
                "Use `const Name = { ... } as const` instead of `enum`.",
            );
        }
    }

    fn visit_ts_import_equals_declaration(&mut self, it: &TSImportEqualsDeclaration<'a>) {
        if it.import_kind.is_type() {
            self.blank(it.span);
            return;
        }
        walk::walk_ts_import_equals_declaration(self, it);
    }

    fn visit_import_declaration(&mut self, it: &ImportDeclaration<'a>) {
        if it.import_kind.is_type() {
            self.blank(it.span);
            return;
        }
        if let Some(specs) = &it.specifiers {
            for spec in specs {
                if let ImportDeclarationSpecifier::ImportSpecifier(sp) = spec
                    && sp.import_kind.is_type()
                {
                    let mut end = sp.span.end as usize;
                    if let Some(comma) = self.find_byte_after(end, it.span.end as usize, b',') {
                        end = comma + 1;
                    }
                    self.blank_range(sp.span.start as usize, end);
                }
            }
        }
    }

    fn visit_export_named_declaration(&mut self, it: &ExportNamedDeclaration<'a>) {
        if it.export_kind.is_type() {
            self.blank(it.span);
            return;
        }
        for sp in &it.specifiers {
            if sp.export_kind.is_type() {
                let mut end = sp.span.end as usize;
                if let Some(comma) = self.find_byte_after(end, it.span.end as usize, b',') {
                    end = comma + 1;
                }
                self.blank_range(sp.span.start as usize, end);
            }
        }
        walk::walk_export_named_declaration(self, it);
    }

    fn visit_export_all_declaration(&mut self, it: &ExportAllDeclaration<'a>) {
        if it.export_kind.is_type() {
            self.blank(it.span);
        }
    }

    fn visit_variable_declaration(&mut self, it: &VariableDeclaration<'a>) {
        if it.declare {
            self.blank(it.span);
            return;
        }
        walk::walk_variable_declaration(self, it);
    }

    fn visit_variable_declarator(&mut self, it: &VariableDeclarator<'a>) {
        if it.definite {
            let search_end = it
                .type_annotation
                .as_ref()
                .map_or(it.span.end as usize, |ta| ta.span.start as usize);
            if let Some(bang) = self.find_byte_after(it.id.span().end as usize, search_end, b'!') {
                self.blank_range(bang, bang + 1);
            }
        }
        walk::walk_variable_declarator(self, it);
    }

    fn visit_arrow_function_expression(&mut self, it: &ArrowFunctionExpression<'a>) {
        walk::walk_arrow_function_expression(self, it);
    }

    fn visit_formal_parameter(&mut self, it: &FormalParameter<'a>) {
        if it.accessibility.is_some() || it.readonly || it.r#override {
            self.fail(
                it.span.start,
                "TypeScript constructor parameter properties are not supported in type-stripped scripts",
                "Assign constructor arguments to fields inside the constructor body instead.",
            );
            return;
        }
        if it.optional {
            let limit = it
                .type_annotation
                .as_ref()
                .map_or(it.span.end as usize, |ta| ta.span.start as usize);
            if let Some(q) = self.find_byte_after(it.pattern.span().end as usize, limit, b'?') {
                self.blank_range(q, q + 1);
            }
        }
        walk::walk_formal_parameter(self, it);
    }

    fn visit_ts_type_annotation(&mut self, it: &TSTypeAnnotation<'a>) {
        self.blank(it.span);
    }

    fn visit_ts_type_parameter_declaration(&mut self, it: &TSTypeParameterDeclaration<'a>) {
        self.blank(it.span);
    }

    fn visit_ts_type_parameter_instantiation(&mut self, it: &TSTypeParameterInstantiation<'a>) {
        self.blank(it.span);
    }

    fn visit_ts_as_expression(&mut self, it: &TSAsExpression<'a>) {
        self.visit_expression(&it.expression);
        let start = self
            .find_keyword_before(it.type_annotation.span().start as usize, b"as")
            .unwrap_or(it.expression.span().end as usize);
        self.blank_range(start, it.span.end as usize);
    }

    fn visit_ts_satisfies_expression(&mut self, it: &TSSatisfiesExpression<'a>) {
        self.visit_expression(&it.expression);
        let start = self
            .find_keyword_before(it.type_annotation.span().start as usize, b"satisfies")
            .unwrap_or(it.expression.span().end as usize);
        self.blank_range(start, it.span.end as usize);
    }

    fn visit_ts_non_null_expression(&mut self, it: &TSNonNullExpression<'a>) {
        self.visit_expression(&it.expression);
        if let Some(bang) = self.find_byte_before(it.span.end as usize, b'!') {
            self.blank_range(bang, bang + 1);
        }
    }

    fn visit_ts_type_assertion(&mut self, it: &TSTypeAssertion<'a>) {
        self.visit_expression(&it.expression);
        if let Some(gt) = self.find_byte_after(
            it.type_annotation.span().end as usize,
            it.expression.span().start as usize,
            b'>',
        ) {
            self.blank_range(it.span.start as usize, gt + 1);
        } else {
            self.blank_range(it.span.start as usize, it.expression.span().start as usize);
        }
    }

    fn visit_class(&mut self, it: &Class<'a>) {
        if it.declare {
            self.blank(it.span);
            return;
        }
        if it.r#abstract {
            let class_kw_limit = it
                .id
                .as_ref()
                .map_or(it.body.span.start as usize, |id| id.span.start as usize);
            self.blank_ts_modifiers_in(it.span.start as usize, class_kw_limit);
        }
        if let Some(first) = it.implements.first()
            && let Some(last) = it.implements.last()
        {
            let start = self
                .find_keyword_before(first.span.start as usize, b"implements")
                .unwrap_or(first.span.start as usize);
            self.blank_range(start, last.span.end as usize);
        }
        walk::walk_class(self, it);
    }

    fn visit_property_definition(&mut self, it: &PropertyDefinition<'a>) {
        if it.declare || it.r#type.is_abstract() {
            self.blank(it.span);
            return;
        }
        self.blank_ts_modifiers_in(it.span.start as usize, it.key.span().start as usize);
        let limit = it
            .type_annotation
            .as_ref()
            .map_or(it.span.end as usize, |ta| ta.span.start as usize);
        if it.optional
            && let Some(q) = self.find_byte_after(it.key.span().end as usize, limit, b'?')
        {
            self.blank_range(q, q + 1);
        }
        if it.definite
            && let Some(b) = self.find_byte_after(it.key.span().end as usize, limit, b'!')
        {
            self.blank_range(b, b + 1);
        }
        walk::walk_property_definition(self, it);
    }

    fn visit_method_definition(&mut self, it: &MethodDefinition<'a>) {
        if it.value.body.is_none() || it.r#type.is_abstract() {
            self.blank(it.span);
            return;
        }
        self.blank_ts_modifiers_in(it.span.start as usize, it.key.span().start as usize);
        if it.optional
            && let Some(q) = self.find_byte_after(
                it.key.span().end as usize,
                it.value.span.start as usize,
                b'?',
            )
        {
            self.blank_range(q, q + 1);
        }
        if self.strip_function_header(&it.value) {
            return;
        }
        walk::walk_method_definition(self, it);
    }

    fn visit_ts_index_signature(&mut self, it: &TSIndexSignature<'a>) {
        self.blank(it.span);
    }
}
