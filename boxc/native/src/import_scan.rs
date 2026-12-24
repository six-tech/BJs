//! Full static import, re-export, and dynamic `import()` scanner via OXC 0.153.0.

use std::collections::HashMap;

use oxc::{
    allocator::Allocator,
    ast::ast::{
        BindingPattern, Declaration, ExportAllDeclaration, ExportFromDeclaration, Expression,
        IdentifierReference, ImportDeclaration, ImportDeclarationSpecifier, ImportExpression,
        Statement, VariableDeclaration, VariableDeclarationKind,
    },
    ast_visit::{Visit, walk},
    parser::Parser,
    semantic::{Scoping, SemanticBuilder, SymbolId},
};
use serde::Serialize;

use crate::{CompileError, DiagnosticKind, Language, diagnostic, parse_options, position_at};

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum ImportKindPayload {
    StaticImport,
    ExportFrom,
    ExportAll,
    DynamicImport,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum ImportSpecifierKindPayload {
    Named,
    Default,
    Namespace,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
pub(crate) struct ImportSpecifierPayload {
    pub(crate) kind: ImportSpecifierKindPayload,
    pub(crate) imported: String,
    pub(crate) local: String,
    pub(crate) is_type: bool,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
pub(crate) struct ImportEntryPayload {
    pub(crate) kind: ImportKindPayload,
    pub(crate) specifier: Option<String>,
    pub(crate) is_type_only: bool,
    pub(crate) is_side_effect: bool,
    pub(crate) is_dynamic_expr: bool,
    pub(crate) specifiers: Vec<ImportSpecifierPayload>,
    pub(crate) span_start: u32,
    pub(crate) span_end: u32,
}

#[derive(Clone, Debug, Eq, PartialEq, Serialize)]
pub(crate) struct ImportScanPayload {
    pub(crate) entries: Vec<ImportEntryPayload>,
    pub(crate) has_dynamic_import: bool,
}

fn static_string_expr(expr: &Expression<'_>) -> Option<String> {
    match expr.get_inner_expression() {
        Expression::StringLiteral(lit) => Some(lit.value.as_str().to_owned()),
        Expression::TemplateLiteral(tpl) if tpl.expressions.is_empty() => tpl
            .quasis
            .iter()
            .map(|q| q.value.cooked.as_deref())
            .collect(),
        _ => None,
    }
}

fn record_top_level_consts(
    decl: &VariableDeclaration<'_>,
    consts: &mut HashMap<SymbolId, Option<String>>,
) {
    let is_const = decl.kind == VariableDeclarationKind::Const;
    for d in &decl.declarations {
        if let BindingPattern::BindingIdentifier(id) = &d.id
            && let Some(sym) = id.symbol_id.get()
        {
            let value = is_const
                .then(|| d.init.as_ref().and_then(static_string_expr))
                .flatten();
            consts
                .entry(sym)
                .and_modify(|existing| *existing = None)
                .or_insert(value);
        }
    }
}

struct FullImportVisitor<'a> {
    source: &'a str,
    allow_dynamic_import: bool,
    freeze_specifier: Option<&'a str>,
    scoping: Scoping,
    consts: HashMap<SymbolId, Option<String>>,
    entries: Vec<ImportEntryPayload>,
    has_dynamic_import: bool,
    error: Option<CompileError>,
}

impl<'a> FullImportVisitor<'a> {
    fn resolve_symbol(&self, id: &IdentifierReference<'_>) -> Option<SymbolId> {
        id.reference_id
            .get()
            .and_then(|ref_id| self.scoping.get_reference(ref_id).symbol_id())
    }

    fn eval_string(&self, expr: &Expression<'_>) -> Option<String> {
        let inner = expr.get_inner_expression();
        static_string_expr(inner).or_else(|| match inner {
            Expression::Identifier(id) => self
                .resolve_symbol(id)
                .and_then(|sym| self.consts.get(&sym).cloned().flatten()),
            _ => None,
        })
    }

    fn check_freeze(&mut self, spec: &str, offset: u32) {
        if self.error.is_none()
            && let Some(freeze) = self.freeze_specifier
            && spec == freeze
        {
            self.error = Some(CompileError {
                kind: DiagnosticKind::Semantic,
                message: format!("unknown module `{freeze}`"),
                position: Some(position_at(self.source, offset as usize)),
            });
        }
    }
}

impl<'a> Visit<'a> for FullImportVisitor<'_> {
    fn visit_import_declaration(&mut self, it: &ImportDeclaration<'a>) {
        let spec = it.source.value.as_str();
        self.check_freeze(spec, it.source.span.start);
        let is_type_only = it.import_kind.is_type();
        let mut specifiers = Vec::new();
        if let Some(specs) = &it.specifiers {
            for s in specs {
                match s {
                    ImportDeclarationSpecifier::ImportSpecifier(named) => {
                        specifiers.push(ImportSpecifierPayload {
                            kind: ImportSpecifierKindPayload::Named,
                            imported: named.imported.name().to_string(),
                            local: named.local.name.to_string(),
                            is_type: is_type_only || named.import_kind.is_type(),
                        });
                    }
                    ImportDeclarationSpecifier::ImportDefaultSpecifier(def) => {
                        specifiers.push(ImportSpecifierPayload {
                            kind: ImportSpecifierKindPayload::Default,
                            imported: "default".to_owned(),
                            local: def.local.name.to_string(),
                            is_type: is_type_only,
                        });
                    }
                    ImportDeclarationSpecifier::ImportNamespaceSpecifier(ns) => {
                        specifiers.push(ImportSpecifierPayload {
                            kind: ImportSpecifierKindPayload::Namespace,
                            imported: "*".to_owned(),
                            local: ns.local.name.to_string(),
                            is_type: is_type_only,
                        });
                    }
                }
            }
        }
        let is_side_effect = !is_type_only && specifiers.is_empty();
        self.entries.push(ImportEntryPayload {
            kind: ImportKindPayload::StaticImport,
            specifier: Some(spec.to_owned()),
            is_type_only,
            is_side_effect,
            is_dynamic_expr: false,
            specifiers,
            span_start: it.span.start,
            span_end: it.span.end,
        });
    }

    fn visit_export_from_declaration(&mut self, it: &ExportFromDeclaration<'a>) {
        let spec = it.source.value.as_str();
        self.check_freeze(spec, it.source.span.start);
        let is_type_only = it.export_kind.is_type();
        let mut specifiers = Vec::new();
        for s in &it.specifiers {
            specifiers.push(ImportSpecifierPayload {
                kind: ImportSpecifierKindPayload::Named,
                imported: s.local.name().to_string(),
                local: s.exported.name().to_string(),
                is_type: is_type_only || s.export_kind.is_type(),
            });
        }
        self.entries.push(ImportEntryPayload {
            kind: ImportKindPayload::ExportFrom,
            specifier: Some(spec.to_owned()),
            is_type_only,
            is_side_effect: false,
            is_dynamic_expr: false,
            specifiers,
            span_start: it.span.start,
            span_end: it.span.end,
        });
    }

    fn visit_export_all_declaration(&mut self, it: &ExportAllDeclaration<'a>) {
        let spec = it.source.value.as_str();
        self.check_freeze(spec, it.source.span.start);
        let is_type_only = it.export_kind.is_type();
        let mut specifiers = Vec::new();
        if let Some(exported) = &it.exported {
            specifiers.push(ImportSpecifierPayload {
                kind: ImportSpecifierKindPayload::Namespace,
                imported: "*".to_owned(),
                local: exported.name().to_string(),
                is_type: is_type_only,
            });
        }
        self.entries.push(ImportEntryPayload {
            kind: ImportKindPayload::ExportAll,
            specifier: Some(spec.to_owned()),
            is_type_only,
            is_side_effect: false,
            is_dynamic_expr: false,
            specifiers,
            span_start: it.span.start,
            span_end: it.span.end,
        });
    }

    fn visit_import_expression(&mut self, it: &ImportExpression<'a>) {
        self.has_dynamic_import = true;
        if !self.allow_dynamic_import {
            if self.error.is_none() {
                self.error = Some(CompileError {
                    kind: DiagnosticKind::Semantic,
                    message: "dynamic `import()` is not allowed; use static imports or enable allow_dynamic_import"
                        .into(),
                    position: Some(position_at(self.source, it.span.start as usize)),
                });
            }
            return;
        }
        match self.eval_string(&it.source) {
            Some(spec) => {
                self.check_freeze(&spec, it.span.start);
                self.entries.push(ImportEntryPayload {
                    kind: ImportKindPayload::DynamicImport,
                    specifier: Some(spec),
                    is_type_only: false,
                    is_side_effect: false,
                    is_dynamic_expr: false,
                    specifiers: Vec::new(),
                    span_start: it.span.start,
                    span_end: it.span.end,
                });
            }
            None => {
                self.entries.push(ImportEntryPayload {
                    kind: ImportKindPayload::DynamicImport,
                    specifier: None,
                    is_type_only: false,
                    is_side_effect: false,
                    is_dynamic_expr: true,
                    specifiers: Vec::new(),
                    span_start: it.span.start,
                    span_end: it.span.end,
                });
            }
        }
        walk::walk_import_expression(self, it);
    }
}

pub(crate) fn scan_imports_full(
    source: &str,
    language: Language,
    allow_dynamic_import: bool,
    freeze_specifier: Option<&str>,
) -> Result<ImportScanPayload, CompileError> {
    crate::nesting::check_for_lang(source, language.is_jsx())?;
    let allocator = Allocator::default();
    let parsed = Parser::new(&allocator, source, language.source_type())
        .with_options(parse_options())
        .parse();
    if let Some(error) = parsed.diagnostics.into_iter().next() {
        return Err(diagnostic(DiagnosticKind::Syntax, source, &error));
    }
    let scoping = SemanticBuilder::new()
        .with_enum_eval(true)
        .build(&parsed.program)
        .semantic
        .into_scoping();

    let mut consts: HashMap<SymbolId, Option<String>> = HashMap::new();
    for stmt in &parsed.program.body {
        match stmt {
            Statement::VariableDeclaration(decl) => record_top_level_consts(decl, &mut consts),
            Statement::ExportDeclaration(exp) => {
                if let Declaration::VariableDeclaration(decl) = &exp.declaration {
                    record_top_level_consts(decl, &mut consts);
                }
            }
            _ => {}
        }
    }

    let mut visitor = FullImportVisitor {
        source,
        allow_dynamic_import,
        freeze_specifier,
        scoping,
        consts,
        entries: Vec::new(),
        has_dynamic_import: false,
        error: None,
    };
    visitor.visit_program(&parsed.program);
    if let Some(err) = visitor.error {
        return Err(err);
    }
    visitor.entries.sort_by_key(|e| e.span_start);
    Ok(ImportScanPayload {
        entries: visitor.entries,
        has_dynamic_import: visitor.has_dynamic_import,
    })
}
