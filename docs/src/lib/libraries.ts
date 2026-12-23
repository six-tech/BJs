export interface Library {
  id: 'btaffy' | 'bintl' | 'bi18n' | 'bdtcg' | 'bjs';
  /** Display name, also the brand in the project switcher. */
  name: string;
  /** GitHub repository name; also the GitHub Pages path. */
  repoName: string;
  /** One line shown in the project switcher. */
  summary: string;
  repo: string;
  /** Published GitHub Pages site. */
  site: string;
  /** API docs URL, if the package is published to a registry (none are today: they are git-tag dependencies). */
  apiDocs?: string;
  pkg: string;
  /** Branch the Pages workflow deploys from. */
  branch: string;
}

const OWNER = 'six-tech';

const make = (lib: Omit<Library, 'repo' | 'site'>): Library => ({
  ...lib,
  repo: `https://github.com/${OWNER}/${lib.repoName}`,
  site: `https://${OWNER.toLowerCase()}.github.io/${lib.repoName}/`,
});

export const libraries: Library[] = [
  make({
    id: 'btaffy',
    name: 'BTaffy',
    repoName: 'BTaffy',
    summary: 'Pure-Blood CSS Flexbox, Grid, and Block layout engine',
    pkg: 'btaffy',
    branch: 'main',
  }),
  make({
    id: 'bintl',
    name: 'BIntl',
    repoName: 'BIntl',
    summary: 'Locale-aware plurals, numbers, dates, and locales in pure Blood',
    pkg: 'bintl',
    branch: 'main',
  }),
  make({
    id: 'bi18n',
    name: 'Bi18n',
    repoName: 'Bi18n',
    summary: 'Translations: Unicode MessageFormat 2 messages, bundles, and a translator in pure Blood',
    pkg: 'bi18n',
    branch: 'main',
  }),
  make({
    id: 'bdtcg',
    name: 'BDtcg',
    repoName: 'BDtcg',
    summary: 'DTCG 2025.10 design tokens, color math, expressions, and 2-stage codegen in Blood',
    pkg: 'bdtcg',
    branch: 'main',
  }),
  make({
    id: 'bjs',
    name: 'BJs',
    repoName: 'BJs',
    summary: 'Swappable JavaScript/TypeScript engine and compiler stack (QuickJS-NG, OXC) for Blood',
    pkg: 'bjs',
    branch: 'main',
  }),
];

export const GITHUB_ORG = `https://github.com/${OWNER}`;

export const libraryById = (id: string): Library => {
  const lib = libraries.find((l) => l.id === id);
  if (!lib) throw new Error(`Unknown library: ${id}`);
  return lib;
};
