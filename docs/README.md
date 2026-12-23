# BJs documentation site

The source of https://six-tech.github.io/BJs/. An [Astro](https://astro.build) static site: a
landing page plus a documentation section with sidebar, table of contents, search (Pagefind), and
prev/next links.

```bash
pnpm install
pnpm dev            # http://localhost:4321/BJs/
pnpm build          # static site in dist/ plus the search index
pnpm check:links    # verify every internal link and anchor in dist/
```

## Where things live

| Path | What |
|---|---|
| `content/index.md` | Landing page: hero, facts, feature cards, quick tour |
| `content/docs/*.md` | Documentation pages; `group` and `order` build the sidebar |
| `site.config.mjs` | Library id, content directory, and repository name |
| `src/` | Layouts, components, styles, and Markdown plugins |

## Deployment

`.github/workflows/docs.yml` builds this directory on every pull request and deploys to GitHub Pages
on a push to `main`. Pages must be set to **Source: GitHub Actions** once in repository settings.
