# Changelog

All notable changes to Blood Browser are documented in this file.

## Unreleased

### Changed

- Sped up case-insensitive attribute selector matching by comparing without
  allocating lower-case copies of the element and selector values.
- Reduced script memory use by allocating property-key and top-level name
  caches only when needed. Module key tables remain available during linking.
- Made reading and iterating `classList` faster by reusing the element's class tokens.
- Avoided copying every inline `style` value just to look for the
  `sibling-` function prefix during style sharing.
- Updated the website header and Context.dev links, including a GitHub link and
  a link-preview image.
- Sped up `querySelectorAll('#id')` when an ID is unique or missing.
- Moved the install and `npx` commands earlier in the website command-line
  sample.
- Made `Array.prototype.copyWithin` faster on ordinary arrays, including ones with holes.
- Added Databuddy visit counting to the published site.
- Reduced memory use when `TypedArray.set` copies between views of the same type and buffer.
- Improved the pull request template's proof prompt.
- Sped up `indexOf`, `lastIndexOf` and `includes` on byte arrays.
- Made depth-tested WebGL draws faster: large triangles are shaded in parallel and
  hidden samples are not shaded, so more of a scene fits the unchanged draw limits.
- Made WebGL draws of small triangles faster on machines with four or more cores: they no longer
  move to a worker thread that has nothing to split.

### Added

- `blood-browser run` takes `--storage-state-in FILE` and `--storage-state-out FILE`: cookies and
  local storage in Playwright's `storageState` form, so that one script can sign in for the next.
- `--disable-frame-rate-limit` for the DevTools server: pages run up to 1000 frames a
  second instead of 60, so tests that wait for frames wait less.
- `--urls-file` for page commands reads URLs from a text file, one per line, or
  from standard input with `-`.
- GitHub community files: issue forms for bugs, features, and site
  compatibility; a Contributor Covenant Code of Conduct; CODEOWNERS;
  Dependabot configuration; and CI checks for repository metadata and the web
  app.

### Fixed

- PowerShell tab completion lists the commands again. It reads the sections of the new
  command-line help.
- `Page.addScriptToEvaluateOnNewDocument` with `runImmediately` and a `worldName`
  makes that isolated world at once even when `source` is empty, as Chrome does.
- The `fill` tool sets date, time, month, week, range and color inputs, and fails
  without touching the field when a control can't hold the value.
- MCP and agent tools find controls by role and name on a freshly opened page,
  before anything else has laid it out.
- Markdown no longer turns check marks and crosses in comparison tables around. An icon
  labelled "Not included" became a check mark, and a check mark with a class such as
  `gap-x-3` became a cross. Such labels are written out, and text for screen readers tells
  what an unknown icon means.
- Clicks go through the parts of an element that `clip-path` cuts away.
- On Windows, `localhost` pages from a server that listens on IPv4 only no longer
  wait a quarter of a second for the refused IPv6 address.

The repository's earlier history does not provide a maintained changelog. See
[GitHub releases](https://github.com/context-dot-dev/blood-browser/releases)
and the commit history for published changes.
