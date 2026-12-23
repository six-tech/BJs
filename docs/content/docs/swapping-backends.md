---
title: Swapping backends
description: Using BJs from companion Blood workspaces like BDtcg and keeping the future bibex (Expo Ibex) swap clean.
group: Architecture
order: 50
---

## Cross-repository workspaces

Blood `0.0.19` requires a shared ancestor `workspace.blood` when one repository depends on another
via `.Path`:

```blood
Workspace {
    members: [
        "BJs/bjs"
        "BJs/bquickjs"
        "BJs/boxc"
        "BDtcg/bdtcg"
        "BDtcg/bdtcg_expressions"
        "BDtcg/bdtcg_gen"
    ]
}
```

## Reserved slot for `bibex`

Library packages (such as `BDtcg/bdtcg_expressions`) declare only
`needs { bjs.JsEngine, bjs.TsCompiler }` and never import `bquickjs` or `boxc` in `src/`. Swapping
backends happens solely at the application or test `provide { ... }` boundary — ready for a future
`bibex` (Expo Ibex) implementation once post-1.0 stabilizes.
