# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.2.0](https://github.com/six-tech/BJs/compare/v0.1.3...v0.2.0) - 2026-12-25

### Added

- *(bjs)* Tier 2 async `JsAppHost` service contract, `TsCompiler`, and `TsAnalyzer`
- *(bquickjs)* pure-C23 Tier 2 `QuickJsApp` host with bytecode compilation and GC tracking
- *(boxc)* JSX/TSX compilation, V3 sourcemaps, minifier, AST JSON, import scan, and `wasm32` support
- *(bjs_web)* Web/Wasm `BrowserHost` bridge with 20-bit/12-bit generational handle tables and `bjs_web.js`

## [0.1.3](https://github.com/six-tech/BJs/compare/v0.1.2...v0.1.3) - 2026-12-24

## [0.1.2](https://github.com/six-tech/BJs/compare/v0.1.1...v0.1.2) - 2026-12-24

## [0.1.1](https://github.com/six-tech/BJs/compare/v0.1.0...v0.1.1) - 2026-12-23

### Fixed

- *(bquickjs)* close sandbox, memory_limit=0, max_result_nodes, exception, and module parity gaps
