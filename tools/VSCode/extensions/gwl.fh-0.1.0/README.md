# FH for VS Code

Language support for [FH](https://github.com/MuresanVladMihail/FH) `.fh` scripts.
It works in VS Code and in editors built on it, such as Cursor.

## Features

- **Syntax highlighting** for keywords, strings with `${...}` interpolation,
  numbers, comments and every built-in function.
- **Standard library namespaces:** `math.sin`, `string.split`, `io.open`,
  `io.tar.open`, `os.time` and `json.parse` are highlighted like the flat
  names (`math_sin`, ...).
- **Completions:**
  - after `math.`, `string.`, `io.`, `io.tar.`, `os.` or `json.`, the
    fields of that namespace;
  - anywhere else, every built-in and namespace name.
- **Hover documentation:** hover over a built-in in either spelling to see
  its signature and description. Both spellings name the same function, and
  the hover says so.

The descriptions come from the FH reference, `docs/doc.mkd`.

## Install

The packaged extension is `fh-0.2.0.vsix`, next to this README.

- **VS Code:** Extensions view → `...` → **Install from VSIX...**, then pick
  the file. From a terminal:
  `code --install-extension tools/VSCode/extensions/gwl.fh-0.1.0/fh-0.2.0.vsix`.
- **Cursor:** the same menu entry, or
  `cursor --install-extension tools/VSCode/extensions/gwl.fh-0.1.0/fh-0.2.0.vsix`.

Version 0.2.0 replaces an installed `murii.fh` 0.1.0. If an older copy of
the extension is installed under another publisher, such as `gwl.fh`,
uninstall it first so that two grammars don't both claim `.fh`.

### JetBrains IDEs (CLion, IntelliJ IDEA, WebStorm, GoLand, ...)

JetBrains IDEs can use the grammar of this extension for highlighting,
including the namespaced names:

1. **Settings → Editor → TextMate Bundles**, then **+**.
2. Pick this directory, `tools/VSCode/extensions/gwl.fh-0.1.0`.

Completions and hover documentation come from `extension.js`, which only
VS Code-based editors run.

## Updating

`builtins.json`, the built-in lists in `syntaxes/fh.tmLanguage.json` and
the `.vsix` file are generated. After changing a built-in or its
documentation, run `python3 tools/gen_editor_support.py` from the FH
repository root.
