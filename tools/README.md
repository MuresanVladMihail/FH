# Editor support for FH

| Editor | Directory | Highlighting | Completions | Hover documentation |
|---|---|---|---|---|
| VS Code, Cursor | `VSCode/extensions/gwl.fh-0.1.0` | yes | yes | yes |
| Sublime Text 4 | `Sublime/FH` | yes | yes | yes |
| JetBrains IDEs (CLion, IntelliJ IDEA, WebStorm, GoLand, ...) | `VSCode/extensions/gwl.fh-0.1.0` as a TextMate bundle | yes | no | no |
| Vim | `vim` | yes | no | no |

Every editor knows every built-in in both spellings: the flat name
(`math_sin`, `io_tar_open`) and the namespaced one (`math.sin`,
`io.tar.open`). Where an editor shows completions and hovers, they give
the signature and description from `docs/doc.mkd`.

## Install

- **VS Code:** Extensions view → `...` → **Install from VSIX...**, then pick
  `VSCode/extensions/gwl.fh-0.1.0/fh-0.2.0.vsix`. The extension's
  [README](VSCode/extensions/gwl.fh-0.1.0/README.md) lists the features.
- **Cursor:** the same menu entry and the same `.vsix` file.
- **Sublime Text:** copy `Sublime/FH` into Sublime's `Packages` directory. See
  [its README](Sublime/FH/README.md). Replace an older copy completely, so
  that `fh_builtins.py` and `fh_builtins.json` come along.
- **JetBrains IDEs:** **Settings → Editor → TextMate Bundles → +**, then pick
  `VSCode/extensions/gwl.fh-0.1.0`.
- **Vim:** copy `vim/ftdetect`, `vim/syntax` and `vim/indent` into the
  matching directories under `~/.vim`.

## Keeping them in sync

The built-in lists, completions, descriptions and the `.vsix` package are
generated from `src/c_funcs.c` and `docs/doc.mkd`. After adding, renaming or
documenting a built-in, run from the repository root:

```sh
python3 tools/gen_editor_support.py          # rewrite the generated files
python3 tools/gen_editor_support.py --check  # exit 1 if any is stale
```

## Tests

```sh
tools/VSCode/test/run.sh               # the extension, inside an installed VS Code
VSCODE=/Applications/Cursor.app/Contents/MacOS/Cursor tools/VSCode/test/run.sh
python3 tools/Sublime/test_fh_builtins.py
```

`run.sh` starts VS Code with a throwaway profile, so your settings and
extensions are untouched. Sublime has no headless mode, so its test checks
the plugin's logic without the editor.
