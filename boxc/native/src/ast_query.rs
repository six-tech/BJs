//! Structured AST JSON projection for JS/TS/JSX/TSX and `*.meta.tsx` files via OXC 0.153.0.

use std::collections::{BTreeMap, BTreeSet};

use oxc::{
    allocator::Allocator,
    ast::ast::{
        ArrayExpressionElement, ArrowFunctionBody, BindingPattern, Declaration,
        ExportDefaultDeclarationKind, Expression, FormalParameters, FunctionBody,
        ImportDeclarationSpecifier, JSXAttributeItem, JSXAttributeName, JSXAttributeValue,
        JSXChild, JSXElement, JSXExpression, ObjectExpression, ObjectPropertyKind, Program,
        PropertyKey, Statement, UnaryOperator, VariableDeclaration,
    },
    ast_visit::{Visit, walk},
    parser::Parser,
    span::{GetSpan, Span},
};
use serde::Serialize;
use serde_json::{Map, Number, Value};

use crate::{CompileError, DiagnosticKind, Language, diagnostic, parse_options};

pub(crate) struct AstQueryConfig<'a> {
    pub(crate) include_jsx_tree: bool,
    pub(crate) include_meta: bool,
    pub(crate) include_occupied_bindings: bool,
    pub(crate) filename: Option<&'a str>,
}

struct LineIndex<'s> {
    text: &'s str,
    starts: Vec<usize>,
}

impl<'s> LineIndex<'s> {
    fn new(text: &'s str) -> Self {
        let mut starts = vec![0usize];
        for (idx, b) in text.bytes().enumerate() {
            if b == b'\n' {
                starts.push(idx + 1);
            }
        }
        Self { text, starts }
    }

    fn line_col(&self, byte_offset: usize) -> (u32, u32) {
        let clamped = byte_offset.min(self.text.len());
        let safe = self.text.floor_char_boundary(clamped);
        let line_idx = match self.starts.binary_search(&safe) {
            Ok(i) => i,
            Err(i) => i.saturating_sub(1),
        };
        let lstart = self.starts[line_idx];
        let col = self.text[lstart..safe].chars().count() as u32 + 1;
        (line_idx as u32 + 1, col)
    }

    fn line_of(&self, byte_offset: usize) -> u32 {
        self.line_col(byte_offset).0
    }
}

#[derive(Clone, Copy, Debug, Serialize)]
struct ByteSpan {
    start: u32,
    end: u32,
}

impl From<Span> for ByteSpan {
    fn from(span: Span) -> Self {
        Self {
            start: span.start,
            end: span.end,
        }
    }
}

#[derive(Serialize)]
struct ImportSpecifierProjection {
    kind: &'static str,
    imported: String,
    local: String,
    is_type: bool,
}

#[derive(Serialize)]
struct ImportProjection {
    source: String,
    is_type_only: bool,
    is_side_effect: bool,
    specifiers: Vec<ImportSpecifierProjection>,
    span: ByteSpan,
    line: u32,
}

#[derive(Serialize)]
struct ExportProjection {
    kind: &'static str,
    #[serde(skip_serializing_if = "Option::is_none")]
    name: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    source: Option<String>,
    is_type_only: bool,
    span: ByteSpan,
    line: u32,
}

#[derive(Serialize)]
struct ComponentProjection {
    name: String,
    exported: &'static str,
    span: ByteSpan,
    line: u32,
    #[serde(rename = "endLine")]
    end_line: u32,
    doc: String,
    #[serde(rename = "propsType", skip_serializing_if = "Option::is_none")]
    props_type: Option<String>,
    #[serde(rename = "propDefaults")]
    prop_defaults: BTreeMap<String, String>,
    #[serde(rename = "renderedTags")]
    rendered_tags: Vec<String>,
    #[serde(rename = "jsxTree", skip_serializing_if = "Option::is_none")]
    jsx_tree: Option<JsxNodeProjection>,
}

#[derive(Serialize)]
struct ClassProjection {
    name: String,
    exported: &'static str,
    span: ByteSpan,
    line: u32,
    #[serde(rename = "endLine")]
    end_line: u32,
    doc: String,
}

#[derive(Serialize)]
struct InterfaceProjection {
    name: String,
    exported: &'static str,
    span: ByteSpan,
    line: u32,
    #[serde(rename = "endLine")]
    end_line: u32,
    doc: String,
}

#[derive(Serialize)]
struct TypeAliasProjection {
    name: String,
    exported: &'static str,
    span: ByteSpan,
    line: u32,
    #[serde(rename = "endLine")]
    end_line: u32,
    doc: String,
}

#[derive(Serialize)]
struct EnumProjection {
    name: String,
    exported: &'static str,
    #[serde(rename = "isConst")]
    is_const: bool,
    #[serde(rename = "isDeclare")]
    is_declare: bool,
    members: Vec<String>,
    span: ByteSpan,
    line: u32,
    #[serde(rename = "endLine")]
    end_line: u32,
    doc: String,
}

#[derive(Serialize)]
struct JsxAttrProjection {
    name: String,
    kind: &'static str,
    #[serde(skip_serializing_if = "Option::is_none")]
    value: Option<Value>,
    raw: String,
    span: ByteSpan,
    line: u32,
    column: u32,
}

#[derive(Serialize)]
struct JsxNodeProjection {
    kind: &'static str,
    name: String,
    span: ByteSpan,
    line: u32,
    column: u32,
    #[serde(rename = "endLine")]
    end_line: u32,
    #[serde(rename = "endColumn")]
    end_column: u32,
    #[serde(skip_serializing_if = "Option::is_none")]
    classes: Option<String>,
    #[serde(rename = "styleLiterals", skip_serializing_if = "Option::is_none")]
    style_literals: Option<BTreeMap<String, Value>>,
    #[serde(skip_serializing_if = "Option::is_none")]
    text: Option<String>,
    attributes: Vec<JsxAttrProjection>,
    children: Vec<JsxNodeProjection>,
}

#[derive(Serialize)]
struct MetaEntryProjection {
    line: u32,
    span: ByteSpan,
    #[serde(skip_serializing_if = "Option::is_none")]
    id: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    component: Option<Value>,
    value: Value,
}

#[derive(Serialize)]
struct MetaProjection {
    kind: &'static str,
    entries: Vec<MetaEntryProjection>,
}

#[derive(Serialize)]
struct AstProjection {
    #[serde(skip_serializing_if = "Option::is_none")]
    filename: Option<String>,
    imports: Vec<ImportProjection>,
    exports: Vec<ExportProjection>,
    #[serde(skip_serializing_if = "Option::is_none")]
    occupied_bindings: Option<Vec<String>>,
    components: Vec<ComponentProjection>,
    classes: Vec<ClassProjection>,
    interfaces: Vec<InterfaceProjection>,
    #[serde(rename = "typeAliases")]
    type_aliases: Vec<TypeAliasProjection>,
    enums: Vec<EnumProjection>,
    #[serde(rename = "jsxTrees", skip_serializing_if = "Option::is_none")]
    jsx_trees: Option<Vec<JsxNodeProjection>>,
    #[serde(skip_serializing_if = "Option::is_none")]
    meta: Option<MetaProjection>,
}

fn slice_span<'a>(source: &'a str, span: Span) -> &'a str {
    let start = (span.start as usize).min(source.len());
    let end = (span.end as usize).min(source.len());
    if start <= end && source.is_char_boundary(start) && source.is_char_boundary(end) {
        &source[start..end]
    } else {
        ""
    }
}

fn doc_before(text: &str, at: usize) -> String {
    let clamped = at.min(text.len());
    let safe = text.floor_char_boundary(clamped);
    let before = text[..safe].trim_end();
    let before = before
        .strip_suffix("default")
        .map(str::trim_end)
        .unwrap_or(before);
    let before = before
        .strip_suffix("export")
        .map(str::trim_end)
        .unwrap_or(before);
    let Some(end) = before.strip_suffix("*/") else {
        return String::new();
    };
    let Some(start) = end.rfind("/**") else {
        return String::new();
    };
    end[start + 3..]
        .lines()
        .map(|line| line.trim().trim_start_matches('*').trim())
        .filter(|line| !line.is_empty())
        .collect::<Vec<_>>()
        .join(" ")
}

fn is_pascal_case(name: &str) -> bool {
    name.chars().next().is_some_and(|c| c.is_ascii_uppercase())
}

fn key_name(key: &PropertyKey<'_>) -> Option<String> {
    match key {
        PropertyKey::StaticIdentifier(i) => Some(i.name.to_string()),
        PropertyKey::StringLiteral(s) => Some(s.value.to_string()),
        _ => None,
    }
}

fn collect_pattern_names(pat: &BindingPattern<'_>, names: &mut BTreeSet<String>) {
    match pat {
        BindingPattern::BindingIdentifier(id) => {
            names.insert(id.name.to_string());
        }
        BindingPattern::ObjectPattern(obj) => {
            for prop in &obj.properties {
                collect_pattern_names(&prop.value, names);
            }
            if let Some(rest) = &obj.rest {
                collect_pattern_names(&rest.argument, names);
            }
        }
        BindingPattern::ArrayPattern(arr) => {
            for elem in arr.elements.iter().flatten() {
                collect_pattern_names(elem, names);
            }
            if let Some(rest) = &arr.rest {
                collect_pattern_names(&rest.argument, names);
            }
        }
        BindingPattern::AssignmentPattern(assign) => {
            collect_pattern_names(&assign.left, names);
        }
    }
}

fn collect_var_names(v: &VariableDeclaration<'_>, names: &mut BTreeSet<String>) {
    for d in &v.declarations {
        collect_pattern_names(&d.id, names);
    }
}

fn occupied_bindings(program: &Program<'_>) -> Vec<String> {
    let mut names = BTreeSet::new();
    for stmt in &program.body {
        match stmt {
            Statement::ImportDeclaration(decl) => {
                for spec in decl.specifiers.iter().flatten() {
                    match spec {
                        ImportDeclarationSpecifier::ImportSpecifier(s) => {
                            names.insert(s.local.name.to_string());
                        }
                        ImportDeclarationSpecifier::ImportDefaultSpecifier(s) => {
                            names.insert(s.local.name.to_string());
                        }
                        ImportDeclarationSpecifier::ImportNamespaceSpecifier(s) => {
                            names.insert(s.local.name.to_string());
                        }
                    }
                }
            }
            Statement::FunctionDeclaration(f) => {
                if let Some(id) = &f.id {
                    names.insert(id.name.to_string());
                }
            }
            Statement::ClassDeclaration(c) => {
                if let Some(id) = &c.id {
                    names.insert(id.name.to_string());
                }
            }
            Statement::VariableDeclaration(v) => collect_var_names(v, &mut names),
            Statement::ExportDeclaration(exp) => match &exp.declaration {
                Declaration::FunctionDeclaration(f) => {
                    if let Some(id) = &f.id {
                        names.insert(id.name.to_string());
                    }
                }
                Declaration::ClassDeclaration(c) => {
                    if let Some(id) = &c.id {
                        names.insert(id.name.to_string());
                    }
                }
                Declaration::VariableDeclaration(v) => collect_var_names(v, &mut names),
                Declaration::TSTypeAliasDeclaration(t) => {
                    names.insert(t.id.name.to_string());
                }
                Declaration::TSInterfaceDeclaration(i) => {
                    names.insert(i.id.name.to_string());
                }
                Declaration::TSEnumDeclaration(e) => {
                    names.insert(e.id.name.to_string());
                }
                _ => {}
            },
            Statement::ExportDefaultDeclaration(exp) => match &exp.declaration {
                ExportDefaultDeclarationKind::FunctionDeclaration(f) => {
                    if let Some(id) = &f.id {
                        names.insert(id.name.to_string());
                    }
                }
                ExportDefaultDeclarationKind::ClassDeclaration(c) => {
                    if let Some(id) = &c.id {
                        names.insert(id.name.to_string());
                    }
                }
                ExportDefaultDeclarationKind::TSInterfaceDeclaration(i) => {
                    names.insert(i.id.name.to_string());
                }
                _ => {}
            },
            Statement::TSTypeAliasDeclaration(t) => {
                names.insert(t.id.name.to_string());
            }
            Statement::TSInterfaceDeclaration(i) => {
                names.insert(i.id.name.to_string());
            }
            Statement::TSEnumDeclaration(e) => {
                names.insert(e.id.name.to_string());
            }
            _ => {}
        }
    }
    names.into_iter().collect()
}

fn json_number_from_f64(val: f64) -> Option<Number> {
    if val.is_finite() && val.fract() == 0.0 {
        if val >= 0.0 && val <= (u64::MAX as f64) && (val as u64 as f64) == val {
            return Some(Number::from(val as u64));
        }
        if val >= (i64::MIN as f64) && val <= (i64::MAX as f64) && (val as i64 as f64) == val {
            return Some(Number::from(val as i64));
        }
    }
    Number::from_f64(val)
}

fn static_literal_value(expr: &Expression<'_>) -> Option<Value> {
    match expr.get_inner_expression() {
        Expression::StringLiteral(s) => Some(Value::String(s.value.to_string())),
        Expression::TemplateLiteral(t) if t.expressions.is_empty() => t.quasis.first().map(|q| {
            Value::String(
                q.value
                    .cooked
                    .as_ref()
                    .map_or_else(|| q.value.raw.to_string(), ToString::to_string),
            )
        }),
        Expression::NumericLiteral(n) => json_number_from_f64(n.value).map(Value::Number),
        Expression::BooleanLiteral(b) => Some(Value::Bool(b.value)),
        Expression::NullLiteral(_) => Some(Value::Null),
        Expression::UnaryExpression(u) => {
            if let Expression::NumericLiteral(n) = u.argument.get_inner_expression() {
                let signed = match u.operator {
                    UnaryOperator::UnaryNegation => -n.value,
                    UnaryOperator::UnaryPlus => n.value,
                    _ => return None,
                };
                json_number_from_f64(signed).map(Value::Number)
            } else {
                None
            }
        }
        _ => None,
    }
}

fn extract_static_style_literals(obj: &ObjectExpression<'_>) -> BTreeMap<String, Value> {
    let mut map = BTreeMap::new();
    for prop in &obj.properties {
        let ObjectPropertyKind::ObjectProperty(p) = prop else {
            continue;
        };
        if p.computed {
            continue;
        }
        let Some(key) = key_name(&p.key) else {
            continue;
        };
        if let Some(val) = static_literal_value(&p.value) {
            map.insert(key, val);
        }
    }
    map
}

fn classify_jsx_tag(name: &str) -> &'static str {
    match name {
        "Slot" => "slot",
        "If" | "Show" => "control-if",
        "Each" | "For" => "control-each",
        "Switch" | "Match" => "control-switch",
        "View" | "ThemeScope" | "Text" | "Scroll" | "Image" | "Svg" | "Canvas" | "Input"
        | "TextArea" | "Fragment" => "element",
        _ if name.chars().next().is_some_and(|c| c.is_ascii_lowercase()) => "element",
        _ => "component",
    }
}

fn build_jsx_element(source: &str, lines: &LineIndex<'_>, el: &JSXElement<'_>) -> JsxNodeProjection {
    let (line, column) = lines.line_col(el.span.start as usize);
    let (end_line, end_column) = lines.line_col(el.span.end as usize);
    let name = slice_span(source, el.opening_element.name.span()).to_owned();
    let kind = classify_jsx_tag(&name);

    let mut classes: Option<String> = None;
    let mut style_literals_map = BTreeMap::new();
    let mut attributes = Vec::new();

    for item in &el.opening_element.attributes {
        match item {
            JSXAttributeItem::Attribute(a) => {
                let attr_name = match &a.name {
                    JSXAttributeName::Identifier(id) => id.name.to_string(),
                    JSXAttributeName::NamespacedName(n) => slice_span(source, n.span).to_owned(),
                };
                let (a_line, a_col) = lines.line_col(a.span.start as usize);
                let (attr_kind, value, raw) = match &a.value {
                    None => ("boolean", Some(Value::Bool(true)), "true".to_owned()),
                    Some(JSXAttributeValue::StringLiteral(s)) => {
                        let s_val = s.value.to_string();
                        if attr_name == "class" || attr_name == "className" {
                            classes = Some(s_val.clone());
                        }
                        (
                            "string",
                            Some(Value::String(s_val)),
                            slice_span(source, s.span).to_owned(),
                        )
                    }
                    Some(JSXAttributeValue::ExpressionContainer(c)) => {
                        let raw_text = slice_span(source, c.span).trim().to_owned();
                        if attr_name == "style" {
                            if let JSXExpression::ObjectExpression(obj) = &c.expression {
                                style_literals_map.extend(extract_static_style_literals(obj));
                            }
                        }
                        if let Some(expr) = c.expression.as_expression() {
                            if let Some(lit) = static_literal_value(expr) {
                                let k = match &lit {
                                    Value::String(s) => {
                                        if attr_name == "class" || attr_name == "className" {
                                            classes = Some(s.clone());
                                        }
                                        "string"
                                    }
                                    Value::Number(_) => "number",
                                    Value::Bool(_) => "boolean",
                                    Value::Null => "null",
                                    _ => "expression",
                                };
                                (k, Some(lit), raw_text)
                            } else {
                                ("expression", None, raw_text)
                            }
                        } else {
                            ("expression", None, raw_text)
                        }
                    }
                    Some(JSXAttributeValue::Element(e)) => {
                        ("jsx", None, slice_span(source, e.span).trim().to_owned())
                    }
                    Some(JSXAttributeValue::Fragment(f)) => {
                        ("jsx", None, slice_span(source, f.span).trim().to_owned())
                    }
                };
                attributes.push(JsxAttrProjection {
                    name: attr_name,
                    kind: attr_kind,
                    value,
                    raw,
                    span: ByteSpan::from(a.span),
                    line: a_line,
                    column: a_col,
                });
            }
            JSXAttributeItem::SpreadAttribute(spread) => {
                let (a_line, a_col) = lines.line_col(spread.span.start as usize);
                attributes.push(JsxAttrProjection {
                    name: "...".to_owned(),
                    kind: "spread",
                    value: None,
                    raw: slice_span(source, spread.span).trim().to_owned(),
                    span: ByteSpan::from(spread.span),
                    line: a_line,
                    column: a_col,
                });
            }
        }
    }

    let mut children = Vec::new();
    let mut text_parts = Vec::new();
    for child in &el.children {
        collect_jsx_child(source, lines, child, &mut children, &mut text_parts);
    }

    let text = if !text_parts.is_empty() && name == "Text" {
        Some(text_parts.join(""))
    } else {
        None
    };

    let style_literals = if style_literals_map.is_empty() {
        None
    } else {
        Some(style_literals_map)
    };

    JsxNodeProjection {
        kind,
        name,
        span: ByteSpan::from(el.span),
        line,
        column,
        end_line,
        end_column,
        classes,
        style_literals,
        text,
        attributes,
        children,
    }
}

fn collect_jsx_child(
    source: &str,
    lines: &LineIndex<'_>,
    child: &JSXChild<'_>,
    children: &mut Vec<JsxNodeProjection>,
    text_parts: &mut Vec<String>,
) {
    match child {
        JSXChild::Element(el) => {
            children.push(build_jsx_element(source, lines, el));
        }
        JSXChild::Fragment(frag) => {
            let (line, column) = lines.line_col(frag.span.start as usize);
            let (end_line, end_column) = lines.line_col(frag.span.end as usize);
            let mut frag_children = Vec::new();
            let mut ignored = Vec::new();
            for nested in &frag.children {
                collect_jsx_child(source, lines, nested, &mut frag_children, &mut ignored);
            }
            children.push(JsxNodeProjection {
                kind: "fragment",
                name: "Fragment".to_owned(),
                span: ByteSpan::from(frag.span),
                line,
                column,
                end_line,
                end_column,
                classes: None,
                style_literals: None,
                text: None,
                attributes: Vec::new(),
                children: frag_children,
            });
        }
        JSXChild::Text(t) => {
            let trimmed = t.value.trim();
            if !trimmed.is_empty() {
                text_parts.push(trimmed.to_owned());
                let (line, column) = lines.line_col(t.span.start as usize);
                let (end_line, end_column) = lines.line_col(t.span.end as usize);
                children.push(JsxNodeProjection {
                    kind: "text",
                    name: "#text".to_owned(),
                    span: ByteSpan::from(t.span),
                    line,
                    column,
                    end_line,
                    end_column,
                    classes: None,
                    style_literals: None,
                    text: Some(trimmed.to_owned()),
                    attributes: Vec::new(),
                    children: Vec::new(),
                });
            }
        }
        JSXChild::ExpressionContainer(ec) => {
            if matches!(ec.expression, JSXExpression::EmptyExpression(_)) {
                return;
            }
            if let Some(expr) = ec.expression.as_expression() {
                match expr.get_inner_expression() {
                    Expression::JSXElement(el) => {
                        children.push(build_jsx_element(source, lines, el));
                        return;
                    }
                    Expression::StringLiteral(s) => {
                        text_parts.push(s.value.to_string());
                    }
                    _ => {}
                }
            }
            let (line, column) = lines.line_col(ec.span.start as usize);
            let (end_line, end_column) = lines.line_col(ec.span.end as usize);
            children.push(JsxNodeProjection {
                kind: "expression",
                name: "#expr".to_owned(),
                span: ByteSpan::from(ec.span),
                line,
                column,
                end_line,
                end_column,
                classes: None,
                style_literals: None,
                text: Some(slice_span(source, ec.span).trim().to_owned()),
                attributes: Vec::new(),
                children: Vec::new(),
            });
        }
        JSXChild::Spread(s) => {
            let (line, column) = lines.line_col(s.span.start as usize);
            let (end_line, end_column) = lines.line_col(s.span.end as usize);
            children.push(JsxNodeProjection {
                kind: "expression",
                name: "#spread".to_owned(),
                span: ByteSpan::from(s.span),
                line,
                column,
                end_line,
                end_column,
                classes: None,
                style_literals: None,
                text: Some(slice_span(source, s.span).trim().to_owned()),
                attributes: Vec::new(),
                children: Vec::new(),
            });
        }
    }
}

struct TagCollector<'a> {
    source: &'a str,
    tags: BTreeSet<String>,
}

impl<'a> Visit<'a> for TagCollector<'_> {
    fn visit_jsx_element(&mut self, it: &JSXElement<'a>) {
        let name = slice_span(self.source, it.opening_element.name.span());
        if !name.is_empty() {
            self.tags.insert(name.to_owned());
        }
        walk::walk_jsx_element(self, it);
    }
}

fn return_expr_from_body<'a>(body: &'a FunctionBody<'a>) -> Option<&'a Expression<'a>> {
    for stmt in body.statements.iter().rev() {
        if let Statement::ReturnStatement(ret) = stmt
            && let Some(arg) = &ret.argument
        {
            return Some(arg);
        }
    }
    None
}

fn return_expr_from_arrow<'a>(body: &'a ArrowFunctionBody<'a>) -> Option<&'a Expression<'a>> {
    match body {
        ArrowFunctionBody::FunctionBody(b) => return_expr_from_body(b),
        other => other.as_expression(),
    }
}

fn extract_props_info(
    params: &FormalParameters<'_>,
    source: &str,
) -> (Option<String>, BTreeMap<String, String>) {
    let mut defaults = BTreeMap::new();
    let Some(first) = params.items.first() else {
        return (None, defaults);
    };
    let props_type = first
        .type_annotation
        .as_ref()
        .map(|ta| slice_span(source, ta.type_annotation.span()).trim().to_owned());
    if let BindingPattern::ObjectPattern(obj) = &first.pattern {
        for prop in &obj.properties {
            if let Some(k) = key_name(&prop.key)
                && let BindingPattern::AssignmentPattern(assign) = &prop.value
            {
                defaults.insert(k, slice_span(source, assign.right.span()).trim().to_owned());
            }
        }
    }
    (props_type, defaults)
}

fn jsx_from_return_expr(
    source: &str,
    lines: &LineIndex<'_>,
    expr: &Expression<'_>,
) -> Option<JsxNodeProjection> {
    match expr.get_inner_expression() {
        Expression::JSXElement(el) => Some(build_jsx_element(source, lines, el)),
        Expression::JSXFragment(frag) => {
            let (line, column) = lines.line_col(frag.span.start as usize);
            let (end_line, end_column) = lines.line_col(frag.span.end as usize);
            let mut children = Vec::new();
            let mut ignored = Vec::new();
            for c in &frag.children {
                collect_jsx_child(source, lines, c, &mut children, &mut ignored);
            }
            Some(JsxNodeProjection {
                kind: "fragment",
                name: "Fragment".to_owned(),
                span: ByteSpan::from(frag.span),
                line,
                column,
                end_line,
                end_column,
                classes: None,
                style_literals: None,
                text: None,
                attributes: Vec::new(),
                children,
            })
        }
        _ => None,
    }
}

fn project_meta_expr(
    source: &str,
    expr: &Expression<'_>,
    import_map: &BTreeMap<String, (String, String)>,
) -> Value {
    let inner = expr.get_inner_expression();
    if let Some(lit) = static_literal_value(inner) {
        return lit;
    }
    match inner {
        Expression::Identifier(id) => {
            let name = id.name.to_string();
            let mut obj = Map::new();
            obj.insert("kind".to_owned(), Value::String("ident".to_owned()));
            obj.insert("name".to_owned(), Value::String(name.clone()));
            if let Some((src, imported)) = import_map.get(&name) {
                let mut imp = Map::new();
                imp.insert("source".to_owned(), Value::String(src.clone()));
                imp.insert("imported".to_owned(), Value::String(imported.clone()));
                obj.insert("import".to_owned(), Value::Object(imp));
            } else {
                obj.insert("import".to_owned(), Value::Null);
            }
            let span = id.span;
            obj.insert(
                "span".to_owned(),
                serde_json::json!({ "start": span.start, "end": span.end }),
            );
            Value::Object(obj)
        }
        Expression::ArrayExpression(arr) => {
            let mut items = Vec::with_capacity(arr.elements.len());
            for elem in &arr.elements {
                match elem {
                    ArrayExpressionElement::SpreadElement(sp) => {
                        items.push(code_projection(source, sp.span));
                    }
                    ArrayExpressionElement::Elision(_) => items.push(Value::Null),
                    other => {
                        if let Some(e) = other.as_expression() {
                            items.push(project_meta_expr(source, e, import_map));
                        }
                    }
                }
            }
            Value::Array(items)
        }
        Expression::ObjectExpression(obj_expr) => {
            let mut map = Map::new();
            for prop in &obj_expr.properties {
                match prop {
                    ObjectPropertyKind::ObjectProperty(p) => {
                        if let Some(k) = key_name(&p.key) {
                            map.insert(k, project_meta_expr(source, &p.value, import_map));
                        }
                    }
                    ObjectPropertyKind::SpreadProperty(sp) => {
                        map.insert("...spread".to_owned(), code_projection(source, sp.span));
                    }
                }
            }
            Value::Object(map)
        }
        _ => code_projection(source, inner.span()),
    }
}

fn code_projection(source: &str, span: Span) -> Value {
    serde_json::json!({
        "kind": "code",
        "span": { "start": span.start, "end": span.end },
        "raw": slice_span(source, span).trim(),
    })
}

fn build_meta_entry(
    source: &str,
    lines: &LineIndex<'_>,
    obj: &ObjectExpression<'_>,
    import_map: &BTreeMap<String, (String, String)>,
) -> MetaEntryProjection {
    let mut id = None;
    let mut component = None;
    let mut map = Map::new();
    for prop in &obj.properties {
        match prop {
            ObjectPropertyKind::ObjectProperty(p) => {
                if let Some(k) = key_name(&p.key) {
                    let projected = project_meta_expr(source, &p.value, import_map);
                    if k == "id" {
                        if let Value::String(s) = &projected {
                            id = Some(s.clone());
                        }
                    } else if k == "component" {
                        component = Some(projected.clone());
                    }
                    map.insert(k, projected);
                }
            }
            ObjectPropertyKind::SpreadProperty(sp) => {
                map.insert("...spread".to_owned(), code_projection(source, sp.span));
            }
        }
    }
    MetaEntryProjection {
        line: lines.line_of(obj.span.start as usize),
        span: ByteSpan::from(obj.span),
        id,
        component,
        value: Value::Object(map),
    }
}

fn extract_meta(
    source: &str,
    lines: &LineIndex<'_>,
    program: &Program<'_>,
    import_map: &BTreeMap<String, (String, String)>,
) -> Option<MetaProjection> {
    for stmt in &program.body {
        let Statement::ExportDefaultDeclaration(export) = stmt else {
            continue;
        };
        let expr = export.declaration.as_expression()?.get_inner_expression();
        match expr {
            Expression::ObjectExpression(obj) => {
                return Some(MetaProjection {
                    kind: "object",
                    entries: vec![build_meta_entry(source, lines, obj, import_map)],
                });
            }
            Expression::ArrayExpression(arr) => {
                let mut entries = Vec::new();
                for elem in &arr.elements {
                    if let Some(Expression::ObjectExpression(obj)) =
                        elem.as_expression().map(|e| e.get_inner_expression())
                    {
                        entries.push(build_meta_entry(source, lines, obj, import_map));
                    }
                }
                return Some(MetaProjection {
                    kind: "array",
                    entries,
                });
            }
            _ => return None,
        }
    }
    None
}

struct TopLevelJsxCollector<'a> {
    source: &'a str,
    lines: &'a LineIndex<'a>,
    trees: Vec<JsxNodeProjection>,
}

impl<'a> Visit<'a> for TopLevelJsxCollector<'_> {
    fn visit_jsx_element(&mut self, it: &JSXElement<'a>) {
        // Capture root JSX element without duplicating nested children as separate roots.
        self.trees.push(build_jsx_element(self.source, self.lines, it));
    }
}

pub(crate) fn parse_ast_json(
    source: &str,
    language: Language,
    config: &AstQueryConfig<'_>,
) -> Result<String, CompileError> {
    crate::nesting::check_for_lang(source, language.is_jsx())?;
    let allocator = Allocator::default();
    let parsed = Parser::new(&allocator, source, language.source_type())
        .with_options(parse_options())
        .parse();
    if let Some(error) = parsed.diagnostics.into_iter().next() {
        return Err(diagnostic(DiagnosticKind::Syntax, source, &error));
    }
    let program = &parsed.program;
    let lines = LineIndex::new(source);

    let mut imports = Vec::new();
    let mut import_map: BTreeMap<String, (String, String)> = BTreeMap::new();
    let mut exports = Vec::new();
    let mut components = Vec::new();
    let mut classes = Vec::new();
    let mut interfaces = Vec::new();
    let mut type_aliases = Vec::new();
    let mut enums = Vec::new();

    for stmt in &program.body {
        match stmt {
            Statement::ImportDeclaration(decl) => {
                let src = decl.source.value.to_string();
                let is_type_only = decl.import_kind.is_type();
                let mut specifiers = Vec::new();
                if let Some(specs) = &decl.specifiers {
                    for spec in specs {
                        match spec {
                            ImportDeclarationSpecifier::ImportSpecifier(s) => {
                                let imported = s.imported.name().to_string();
                                let local = s.local.name.to_string();
                                let is_t = is_type_only || s.import_kind.is_type();
                                if !is_t {
                                    import_map.insert(local.clone(), (src.clone(), imported.clone()));
                                }
                                specifiers.push(ImportSpecifierProjection {
                                    kind: "named",
                                    imported,
                                    local,
                                    is_type: is_t,
                                });
                            }
                            ImportDeclarationSpecifier::ImportDefaultSpecifier(s) => {
                                let local = s.local.name.to_string();
                                if !is_type_only {
                                    import_map.insert(local.clone(), (src.clone(), "default".to_owned()));
                                }
                                specifiers.push(ImportSpecifierProjection {
                                    kind: "default",
                                    imported: "default".to_owned(),
                                    local,
                                    is_type: is_type_only,
                                });
                            }
                            ImportDeclarationSpecifier::ImportNamespaceSpecifier(s) => {
                                let local = s.local.name.to_string();
                                if !is_type_only {
                                    import_map.insert(local.clone(), (src.clone(), "*".to_owned()));
                                }
                                specifiers.push(ImportSpecifierProjection {
                                    kind: "namespace",
                                    imported: "*".to_owned(),
                                    local,
                                    is_type: is_type_only,
                                });
                            }
                        }
                    }
                }
                let is_side_effect = !is_type_only && specifiers.is_empty();
                imports.push(ImportProjection {
                    source: src,
                    is_type_only,
                    is_side_effect,
                    specifiers,
                    span: ByteSpan::from(decl.span),
                    line: lines.line_of(decl.span.start as usize),
                });
            }
            Statement::ExportNamedDeclaration(exp) => {
                let is_t = exp.export_kind.is_type();
                for sp in &exp.specifiers {
                    exports.push(ExportProjection {
                        kind: "named",
                        name: Some(sp.exported.name().to_string()),
                        source: None,
                        is_type_only: is_t || sp.export_kind.is_type(),
                        span: ByteSpan::from(sp.span),
                        line: lines.line_of(sp.span.start as usize),
                    });
                }
            }
            Statement::ExportFromDeclaration(exp) => {
                let is_t = exp.export_kind.is_type();
                let src = Some(exp.source.value.to_string());
                for sp in &exp.specifiers {
                    exports.push(ExportProjection {
                        kind: "reexport",
                        name: Some(sp.exported.name().to_string()),
                        source: src.clone(),
                        is_type_only: is_t || sp.export_kind.is_type(),
                        span: ByteSpan::from(sp.span),
                        line: lines.line_of(sp.span.start as usize),
                    });
                }
            }
            Statement::ExportAllDeclaration(exp) => {
                exports.push(ExportProjection {
                    kind: "export_all",
                    name: exp.exported.as_ref().map(|e| e.name().to_string()),
                    source: Some(exp.source.value.to_string()),
                    is_type_only: exp.export_kind.is_type(),
                    span: ByteSpan::from(exp.span),
                    line: lines.line_of(exp.span.start as usize),
                });
            }
            Statement::ExportDefaultDeclaration(exp) => {
                let name = match &exp.declaration {
                    ExportDefaultDeclarationKind::FunctionDeclaration(f) => {
                        let fn_name = f.id.as_ref().map(|id| id.name.to_string());
                        if let Some(id) = &f.id
                            && is_pascal_case(id.name.as_str())
                        {
                            let mut tc = TagCollector {
                                source,
                                tags: BTreeSet::new(),
                            };
                            tc.visit_function(f, oxc::syntax::scope::ScopeFlags::empty());
                            let (props_type, prop_defaults) = extract_props_info(&f.params, source);
                            let jsx_tree = if config.include_jsx_tree {
                                f.body
                                    .as_ref()
                                    .and_then(|b| return_expr_from_body(b))
                                    .and_then(|e| jsx_from_return_expr(source, &lines, e))
                            } else {
                                None
                            };
                            components.push(ComponentProjection {
                                name: id.name.to_string(),
                                exported: "default",
                                span: ByteSpan::from(exp.span),
                                line: lines.line_of(exp.span.start as usize),
                                end_line: lines.line_of(exp.span.end as usize),
                                doc: doc_before(source, exp.span.start as usize),
                                props_type,
                                prop_defaults,
                                rendered_tags: tc.tags.into_iter().collect(),
                                jsx_tree,
                            });
                        }
                        fn_name
                    }
                    ExportDefaultDeclarationKind::ClassDeclaration(c) => {
                        let cls_name = c.id.as_ref().map(|id| id.name.to_string());
                        if let Some(id) = &c.id {
                            classes.push(ClassProjection {
                                name: id.name.to_string(),
                                exported: "default",
                                span: ByteSpan::from(exp.span),
                                line: lines.line_of(exp.span.start as usize),
                                end_line: lines.line_of(exp.span.end as usize),
                                doc: doc_before(source, exp.span.start as usize),
                            });
                        }
                        cls_name
                    }
                    ExportDefaultDeclarationKind::TSInterfaceDeclaration(i) => {
                        interfaces.push(InterfaceProjection {
                            name: i.id.name.to_string(),
                            exported: "default",
                            span: ByteSpan::from(exp.span),
                            line: lines.line_of(exp.span.start as usize),
                            end_line: lines.line_of(exp.span.end as usize),
                            doc: doc_before(source, exp.span.start as usize),
                        });
                        Some(i.id.name.to_string())
                    }
                    _ => None,
                };
                exports.push(ExportProjection {
                    kind: "default",
                    name,
                    source: None,
                    is_type_only: false,
                    span: ByteSpan::from(exp.span),
                    line: lines.line_of(exp.span.start as usize),
                });
            }
            Statement::ExportDeclaration(exp) => {
                collect_declaration(
                    &exp.declaration,
                    exp.span,
                    "named",
                    source,
                    &lines,
                    config.include_jsx_tree,
                    &mut exports,
                    &mut components,
                    &mut classes,
                    &mut interfaces,
                    &mut type_aliases,
                    &mut enums,
                );
            }
            Statement::FunctionDeclaration(f) => {
                if let Some(id) = &f.id
                    && is_pascal_case(id.name.as_str())
                {
                    let mut tc = TagCollector {
                        source,
                        tags: BTreeSet::new(),
                    };
                    tc.visit_function(f, oxc::syntax::scope::ScopeFlags::empty());
                    let (props_type, prop_defaults) = extract_props_info(&f.params, source);
                    let jsx_tree = if config.include_jsx_tree {
                        f.body
                            .as_ref()
                            .and_then(|b| return_expr_from_body(b))
                            .and_then(|e| jsx_from_return_expr(source, &lines, e))
                    } else {
                        None
                    };
                    components.push(ComponentProjection {
                        name: id.name.to_string(),
                        exported: "none",
                        span: ByteSpan::from(f.span),
                        line: lines.line_of(f.span.start as usize),
                        end_line: lines.line_of(f.span.end as usize),
                        doc: doc_before(source, f.span.start as usize),
                        props_type,
                        prop_defaults,
                        rendered_tags: tc.tags.into_iter().collect(),
                        jsx_tree,
                    });
                }
            }
            Statement::VariableDeclaration(v) => {
                collect_var_components(
                    v,
                    v.span,
                    "none",
                    source,
                    &lines,
                    config.include_jsx_tree,
                    &mut components,
                );
            }
            Statement::ClassDeclaration(c) => {
                if let Some(id) = &c.id {
                    classes.push(ClassProjection {
                        name: id.name.to_string(),
                        exported: "none",
                        span: ByteSpan::from(c.span),
                        line: lines.line_of(c.span.start as usize),
                        end_line: lines.line_of(c.span.end as usize),
                        doc: doc_before(source, c.span.start as usize),
                    });
                }
            }
            Statement::TSInterfaceDeclaration(i) => {
                interfaces.push(InterfaceProjection {
                    name: i.id.name.to_string(),
                    exported: "none",
                    span: ByteSpan::from(i.span),
                    line: lines.line_of(i.span.start as usize),
                    end_line: lines.line_of(i.span.end as usize),
                    doc: doc_before(source, i.span.start as usize),
                });
            }
            Statement::TSTypeAliasDeclaration(t) => {
                type_aliases.push(TypeAliasProjection {
                    name: t.id.name.to_string(),
                    exported: "none",
                    span: ByteSpan::from(t.span),
                    line: lines.line_of(t.span.start as usize),
                    end_line: lines.line_of(t.span.end as usize),
                    doc: doc_before(source, t.span.start as usize),
                });
            }
            Statement::TSEnumDeclaration(e) => {
                let members = e
                    .body
                    .members
                    .iter()
                    .map(|m| slice_span(source, m.id.span()).to_owned())
                    .collect();
                enums.push(EnumProjection {
                    name: e.id.name.to_string(),
                    exported: "none",
                    is_const: e.r#const,
                    is_declare: e.declare,
                    members,
                    span: ByteSpan::from(e.span),
                    line: lines.line_of(e.span.start as usize),
                    end_line: lines.line_of(e.span.end as usize),
                    doc: doc_before(source, e.span.start as usize),
                });
            }
            _ => {}
        }
    }

    let occupied = if config.include_occupied_bindings {
        Some(occupied_bindings(program))
    } else {
        None
    };

    let jsx_trees = if config.include_jsx_tree {
        let mut collector = TopLevelJsxCollector {
            source,
            lines: &lines,
            trees: Vec::new(),
        };
        collector.visit_program(program);
        Some(collector.trees)
    } else {
        None
    };

    let meta = if config.include_meta {
        extract_meta(source, &lines, program, &import_map)
    } else {
        None
    };

    let projection = AstProjection {
        filename: config.filename.map(str::to_owned),
        imports,
        exports,
        occupied_bindings: occupied,
        components,
        classes,
        interfaces,
        type_aliases,
        enums,
        jsx_trees,
        meta,
    };
    serde_json::to_string(&projection).map_err(|err| CompileError {
        kind: DiagnosticKind::HostError,
        message: format!("failed to serialize AST projection JSON: {err}"),
        position: None,
    })
}

#[allow(clippy::too_many_arguments)]
fn collect_declaration(
    decl: &Declaration<'_>,
    outer_span: Span,
    exported: &'static str,
    source: &str,
    lines: &LineIndex<'_>,
    include_jsx_tree: bool,
    exports: &mut Vec<ExportProjection>,
    components: &mut Vec<ComponentProjection>,
    classes: &mut Vec<ClassProjection>,
    interfaces: &mut Vec<InterfaceProjection>,
    type_aliases: &mut Vec<TypeAliasProjection>,
    enums: &mut Vec<EnumProjection>,
) {
    match decl {
        Declaration::FunctionDeclaration(f) => {
            if let Some(id) = &f.id {
                exports.push(ExportProjection {
                    kind: "named",
                    name: Some(id.name.to_string()),
                    source: None,
                    is_type_only: false,
                    span: ByteSpan::from(outer_span),
                    line: lines.line_of(outer_span.start as usize),
                });
                if is_pascal_case(id.name.as_str()) {
                    let mut tc = TagCollector {
                        source,
                        tags: BTreeSet::new(),
                    };
                    tc.visit_function(f, oxc::syntax::scope::ScopeFlags::empty());
                    let (props_type, prop_defaults) = extract_props_info(&f.params, source);
                    let jsx_tree = if include_jsx_tree {
                        f.body
                            .as_ref()
                            .and_then(|b| return_expr_from_body(b))
                            .and_then(|e| jsx_from_return_expr(source, lines, e))
                    } else {
                        None
                    };
                    components.push(ComponentProjection {
                        name: id.name.to_string(),
                        exported,
                        span: ByteSpan::from(outer_span),
                        line: lines.line_of(outer_span.start as usize),
                        end_line: lines.line_of(outer_span.end as usize),
                        doc: doc_before(source, outer_span.start as usize),
                        props_type,
                        prop_defaults,
                        rendered_tags: tc.tags.into_iter().collect(),
                        jsx_tree,
                    });
                }
            }
        }
        Declaration::VariableDeclaration(v) => {
            let mut names = BTreeSet::new();
            collect_var_names(v, &mut names);
            for name in names {
                exports.push(ExportProjection {
                    kind: "named",
                    name: Some(name),
                    source: None,
                    is_type_only: false,
                    span: ByteSpan::from(outer_span),
                    line: lines.line_of(outer_span.start as usize),
                });
            }
            collect_var_components(
                v,
                outer_span,
                exported,
                source,
                lines,
                include_jsx_tree,
                components,
            );
        }
        Declaration::ClassDeclaration(c) => {
            if let Some(id) = &c.id {
                exports.push(ExportProjection {
                    kind: "named",
                    name: Some(id.name.to_string()),
                    source: None,
                    is_type_only: false,
                    span: ByteSpan::from(outer_span),
                    line: lines.line_of(outer_span.start as usize),
                });
                classes.push(ClassProjection {
                    name: id.name.to_string(),
                    exported,
                    span: ByteSpan::from(outer_span),
                    line: lines.line_of(outer_span.start as usize),
                    end_line: lines.line_of(outer_span.end as usize),
                    doc: doc_before(source, outer_span.start as usize),
                });
            }
        }
        Declaration::TSInterfaceDeclaration(i) => {
            exports.push(ExportProjection {
                kind: "named",
                name: Some(i.id.name.to_string()),
                source: None,
                is_type_only: true,
                span: ByteSpan::from(outer_span),
                line: lines.line_of(outer_span.start as usize),
            });
            interfaces.push(InterfaceProjection {
                name: i.id.name.to_string(),
                exported,
                span: ByteSpan::from(outer_span),
                line: lines.line_of(outer_span.start as usize),
                end_line: lines.line_of(outer_span.end as usize),
                doc: doc_before(source, outer_span.start as usize),
            });
        }
        Declaration::TSTypeAliasDeclaration(t) => {
            exports.push(ExportProjection {
                kind: "named",
                name: Some(t.id.name.to_string()),
                source: None,
                is_type_only: true,
                span: ByteSpan::from(outer_span),
                line: lines.line_of(outer_span.start as usize),
            });
            type_aliases.push(TypeAliasProjection {
                name: t.id.name.to_string(),
                exported,
                span: ByteSpan::from(outer_span),
                line: lines.line_of(outer_span.start as usize),
                end_line: lines.line_of(outer_span.end as usize),
                doc: doc_before(source, outer_span.start as usize),
            });
        }
        Declaration::TSEnumDeclaration(e) => {
            exports.push(ExportProjection {
                kind: "named",
                name: Some(e.id.name.to_string()),
                source: None,
                is_type_only: false,
                span: ByteSpan::from(outer_span),
                line: lines.line_of(outer_span.start as usize),
            });
            let members = e
                .body
                .members
                .iter()
                .map(|m| slice_span(source, m.id.span()).to_owned())
                .collect();
            enums.push(EnumProjection {
                name: e.id.name.to_string(),
                exported,
                is_const: e.r#const,
                is_declare: e.declare,
                members,
                span: ByteSpan::from(outer_span),
                line: lines.line_of(outer_span.start as usize),
                end_line: lines.line_of(outer_span.end as usize),
                doc: doc_before(source, outer_span.start as usize),
            });
        }
        _ => {}
    }
}

fn collect_var_components(
    v: &VariableDeclaration<'_>,
    outer_span: Span,
    exported: &'static str,
    source: &str,
    lines: &LineIndex<'_>,
    include_jsx_tree: bool,
    components: &mut Vec<ComponentProjection>,
) {
    for decl in &v.declarations {
        let BindingPattern::BindingIdentifier(id) = &decl.id else {
            continue;
        };
        if !is_pascal_case(id.name.as_str()) {
            continue;
        }
        let Some(init) = &decl.init else {
            continue;
        };
        match init.get_inner_expression() {
            Expression::ArrowFunctionExpression(arrow) => {
                let mut tc = TagCollector {
                    source,
                    tags: BTreeSet::new(),
                };
                tc.visit_arrow_function_expression(arrow);
                let (props_type, prop_defaults) = extract_props_info(&arrow.params, source);
                let jsx_tree = if include_jsx_tree {
                    return_expr_from_arrow(&arrow.body)
                        .and_then(|e| jsx_from_return_expr(source, lines, e))
                } else {
                    None
                };
                components.push(ComponentProjection {
                    name: id.name.to_string(),
                    exported,
                    span: ByteSpan::from(outer_span),
                    line: lines.line_of(outer_span.start as usize),
                    end_line: lines.line_of(outer_span.end as usize),
                    doc: doc_before(source, outer_span.start as usize),
                    props_type,
                    prop_defaults,
                    rendered_tags: tc.tags.into_iter().collect(),
                    jsx_tree,
                });
            }
            Expression::FunctionExpression(f) => {
                let mut tc = TagCollector {
                    source,
                    tags: BTreeSet::new(),
                };
                tc.visit_function(f, oxc::syntax::scope::ScopeFlags::empty());
                let (props_type, prop_defaults) = extract_props_info(&f.params, source);
                let jsx_tree = if include_jsx_tree {
                    f.body
                        .as_ref()
                        .and_then(|b| return_expr_from_body(b))
                        .and_then(|e| jsx_from_return_expr(source, lines, e))
                } else {
                    None
                };
                components.push(ComponentProjection {
                    name: id.name.to_string(),
                    exported,
                    span: ByteSpan::from(outer_span),
                    line: lines.line_of(outer_span.start as usize),
                    end_line: lines.line_of(outer_span.end as usize),
                    doc: doc_before(source, outer_span.start as usize),
                    props_type,
                    prop_defaults,
                    rendered_tags: tc.tags.into_iter().collect(),
                    jsx_tree,
                });
            }
            _ => {}
        }
    }
}
