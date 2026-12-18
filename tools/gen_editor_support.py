#!/usr/bin/env python3
"""Regenerate the editor support in tools/ from the interpreter and its docs.

The list of built-ins comes from fh_std_c_funcs[] in src/c_funcs.c (plus the
len/append intrinsics), and each one's signature and description from the
tables in docs/doc.mkd, section 2. From those this writes:

  - the built-in data the VS Code extension and the Sublime plugin show in
    completions and on hover (builtins.json, fh_builtins.json);
  - the built-in and namespace lists in the Sublime, VS Code and vim grammars;
  - the function completions in FH.sublime-completions (the snippets,
    keywords and constants in that file are kept as they are);
  - the VS Code extension's package (.vsix).

Run it after adding, renaming or documenting a built-in:

    python3 tools/gen_editor_support.py          # rewrite the files
    python3 tools/gen_editor_support.py --check  # exit 1 if any is stale

Only the Python standard library is needed.
"""

import html
import io
import json
import os
import re
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VSCODE = os.path.join(ROOT, 'tools', 'VSCode', 'extensions', 'gwl.fh-0.1.0')
SUBLIME = os.path.join(ROOT, 'tools', 'Sublime', 'FH')
VIM_SYNTAX = os.path.join(ROOT, 'tools', 'vim', 'syntax', 'fh.vim')

# Must match std_namespaces[] and std_families[] in src/c_funcs.c.
NAMESPACES = ['math', 'io', 'string', 'os', 'json', 'net']
FAMILIES = {'io': ['tar'], 'net': ['packet', 'schema', 'history']}
ALL_NAMESPACES = NAMESPACES + ['%s.%s' % (ns, f) for ns in NAMESPACES for f in FAMILIES.get(ns, [])]
INTRINSICS = ['len', 'append']

stale = []
check_only = '--check' in sys.argv[1:]


def rel(path):
    return os.path.relpath(path, ROOT)


def emit(path, data):
    if isinstance(data, str):
        data = data.encode('utf-8')
    try:
        with open(path, 'rb') as f:
            if f.read() == data:
                return
    except FileNotFoundError:
        pass
    stale.append(rel(path))
    if not check_only:
        with open(path, 'wb') as f:
            f.write(data)


def read(path):
    with open(path, encoding='utf-8') as f:
        return f.read()


# --- what the interpreter registers ------------------------------------------

def std_functions():
    src = read(os.path.join(ROOT, 'src', 'c_funcs.c'))
    start = src.index('const struct fh_named_c_func fh_std_c_funcs[] = {')
    table = src[start:src.index('};', start)]
    return re.findall(r'DEF_FN\((\w+)\)', table)


def namespace_of(name):
    """('math', 'sin') for math_sin, ('io.tar', 'open') for io_tar_open."""
    prefix, sep, field = name.partition('_')
    if not sep or prefix not in NAMESPACES or not field:
        return None
    for family in FAMILIES.get(prefix, []):
        if field.startswith(family + '_'):
            return prefix + '.' + family, field[len(family) + 1:]
    return prefix, field


def category_of(name):
    ns = namespace_of(name)
    if ns:
        return 'tar' if ns[0] == 'io.tar' else ns[0].split('.')[0]
    if name == 'gc' or name.startswith('gc_'):
        return 'gc'
    return 'core'


# --- what the documentation says ---------------------------------------------

SIG_RE = re.compile(r'`([A-Za-z_][A-Za-z0-9_]*)\(([^`]*)\)`')


def documented():
    doc = read(os.path.join(ROOT, 'docs', 'doc.mkd'))
    start = doc.index('### 2.1 ')      # skip the namespace table above it
    end = doc.index('## See also', start)
    found = {}
    for line in doc[start:end].splitlines():
        if not line.startswith('| `'):
            continue
        cells = [c.strip() for c in line.strip().strip('|').split(' | ')]
        if len(cells) < 2:
            continue
        for m in SIG_RE.finditer(cells[0]):
            found.setdefault(m.group(1), []).append((m.group(1) + '(' + m.group(2) + ')', cells[-1]))
    return found


def md_to_html(text):
    out = html.escape(text, quote=False)
    out = re.sub(r'`([^`]*)`', r'<code>\1</code>', out)
    out = re.sub(r'\*\*([^*]+)\*\*', r'<b>\1</b>', out)
    return out


def build_data():
    names = std_functions() + INTRINSICS
    docs = documented()
    missing = [n for n in names if n not in docs]
    if missing:
        sys.exit('undocumented in docs/doc.mkd section 2: ' + ', '.join(missing))

    functions = {}
    namespaces = {ns: {} for ns in ALL_NAMESPACES}
    for name in sorted(names):
        rows = docs[name]
        sigs = [sig for sig, _ in rows]
        if len(rows) == 1:
            doc = rows[0][1]
        else:
            doc = '\n'.join('- `%s`: %s' % row for row in rows)
        if len(rows) == 1:
            doc_html = md_to_html(rows[0][1])
        else:
            doc_html = '<br>'.join('<code>%s</code>: %s' % (html.escape(sig, quote=False), md_to_html(d))
                                   for sig, d in rows)
        entry = {'category': category_of(name), 'signatures': sigs, 'doc': doc,
                 'doc_html': doc_html}
        ns = namespace_of(name)
        if ns:
            prefix = name[:len(name) - len(ns[1])]
            dotted = ns[0] + '.' + ns[1]
            entry['namespaced'] = dotted
            entry['namespaced_signatures'] = [dotted + s[len(prefix) + len(ns[1]):] for s in sigs]
            namespaces[ns[0]][ns[1]] = name
        functions[name] = entry
    for ns in namespaces:
        namespaces[ns] = dict(sorted(namespaces[ns].items()))
    return {'generated_by': 'tools/gen_editor_support.py',
            'namespaces': namespaces, 'functions': functions}


# --- outputs -----------------------------------------------------------------

def dump_json(obj):
    return json.dumps(obj, indent=2, ensure_ascii=False) + '\n'


def by_category(data):
    cats = {}
    for name, fn in data['functions'].items():
        cats.setdefault(fn['category'], []).append(name)
    return cats


def sublime_syntax(data):
    path = os.path.join(SUBLIME, 'FH.sublime-syntax')
    s = read(path)
    cats = by_category(data)
    lists = {
        'builtin_core': cats['core'], 'builtin_gc': cats['gc'],
        'builtin_io': cats['io'] + cats['tar'], 'builtin_json': cats['json'],
        'builtin_math': cats['math'], 'builtin_net': cats['net'], 'builtin_os': cats['os'],
        'builtin_string': cats['string'],
    }
    for ns, fields in data['namespaces'].items():
        lists['ns_' + ns.replace('.', '_')] = list(fields)
    for key, words in lists.items():
        line = "  %s: '%s'" % (key, '|'.join(sorted(words)))
        s, n = re.subn(r"^  %s: '.*'$" % key, lambda m: line, s, flags=re.M)
        if n != 1:
            sys.exit('%s: expected one "%s:" variable' % (rel(path), key))
    emit(path, s)


def sublime_completions(data):
    path = os.path.join(SUBLIME, 'FH.sublime-completions')
    current = json.loads(read(path))
    # Keep what is written by hand: snippets, keywords, constants.
    kept = [c for c in current['completions']
            if isinstance(c.get('kind'), list) and c['kind'][0] != 'function']
    funcs = []
    for name, fn in data['functions'].items():
        details = fn['doc_html'].split('<br>')[0]
        if fn.get('namespaced'):
            details += ' Also <code>%s</code>.' % fn['namespaced']
        funcs.append({
            'trigger': name,
            'contents': name + '($0)',
            'kind': ['function', 'f', 'FH ' + fn['category']],
            'details': details,
        })
    current['completions'] = kept + funcs
    emit(path, json.dumps(current, indent=2, ensure_ascii=False) + '\n')
    emit(os.path.join(SUBLIME, 'fh_builtins.json'), dump_json(data))


def ns_patterns(data):
    pats = []
    for ns, fields in sorted(data['namespaces'].items(), key=lambda kv: -len(kv[0])):
        parts = ns.split('.')
        rx = r'\b' + r'\s*(\.)\s*'.join('(%s)' % p for p in parts)
        rx += r'\s*(\.)\s*(%s)\b' % '|'.join(fields)
        caps, i = {}, 1
        for _ in parts:
            caps[str(i)] = {'name': 'support.module.fh'}
            caps[str(i + 1)] = {'name': 'punctuation.accessor.fh'}
            i += 2
        caps[str(i)] = {'name': 'support.function.builtin.fh'}
        pats.append({'match': rx, 'captures': caps})
    return pats


def vscode(data):
    gpath = os.path.join(VSCODE, 'syntaxes', 'fh.tmLanguage.json')
    grammar = json.loads(read(gpath))
    grammar['repository']['builtins']['match'] = r'\b(?:%s)\b' % '|'.join(sorted(data['functions']))
    grammar['repository']['namespaces'] = {'patterns': ns_patterns(data)}
    top = grammar['patterns']
    if {'include': '#namespaces'} not in top:
        top.insert(top.index({'include': '#builtins'}), {'include': '#namespaces'})
    emit(gpath, dump_json(grammar))
    emit(os.path.join(VSCODE, 'builtins.json'), dump_json(data))


def vim(data):
    s = read(VIM_SYNTAX)
    keyword = 'syntax keyword fhSimpleKeyword ' + ' '.join(sorted(data['functions']))
    s, n = re.subn(r'^syntax keyword fhSimpleKeyword .*$', lambda m: keyword, s, flags=re.M)
    if n != 1:
        sys.exit(rel(VIM_SYNTAX) + ': expected one fhSimpleKeyword keyword line')
    # vim keywords win over matches at the same column (`string` is an
    # fhKeyword), so each match anchors on the field with a look-behind.
    lines = ['" Namespaced built-ins: math.sin, io.tar.open, ... (generated by tools/gen_editor_support.py)']
    for ns, fields in sorted(data['namespaces'].items(), key=lambda kv: -len(kv[0])):
        lead = r'\s*\.\s*'.join(ns.split('.'))
        lines.append(r'syntax match fhSimpleKeyword "\%%(\<%s\s*\.\s*\)\@<=\%%(%s\)\>"'
                     % (lead, r'\|'.join(fields)))
    block = '\n'.join(lines) + '\n'
    s, n = re.subn(r'^" Namespaced built-ins:.*\n(?:syntax match fhSimpleKeyword .*\n)+',
                   lambda m: block, s, flags=re.M)
    if n != 1:
        sys.exit(rel(VIM_SYNTAX) + ': expected one namespaced built-ins block')
    emit(VIM_SYNTAX, s)


CONTENT_TYPES = ('<?xml version="1.0" encoding="utf-8"?>\n'
                 '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
                 '<Default Extension=".json" ContentType="application/json"/>'
                 '<Default Extension=".js" ContentType="application/javascript"/>'
                 '<Default Extension=".md" ContentType="text/markdown"/>'
                 '<Default Extension=".vsixmanifest" ContentType="text/xml"/>'
                 '</Types>\n')

VSIX_FILES = ['package.json', 'extension.js', 'builtins.json', 'language-configuration.json',
              'syntaxes/fh.tmLanguage.json', 'README.md', 'CHANGELOG.md']


def vsix_manifest(pkg):
    esc = lambda v: html.escape(v, quote=True)
    return f'''<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011" xmlns:d="http://schemas.microsoft.com/developer/vsx-schema-design/2011">
  <Metadata>
    <Identity Language="en-US" Id="{esc(pkg['name'])}" Version="{esc(pkg['version'])}" Publisher="{esc(pkg['publisher'])}"/>
    <DisplayName>{esc(pkg['displayName'])}</DisplayName>
    <Description xml:space="preserve">{esc(pkg['description'])}</Description>
    <Tags>fh,FH,__ext_fh</Tags>
    <Categories>{esc(','.join(pkg['categories']))}</Categories>
    <GalleryFlags>Public</GalleryFlags>
    <Properties>
      <Property Id="Microsoft.VisualStudio.Code.Engine" Value="{esc(pkg['engines']['vscode'])}" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionDependencies" Value="" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionKind" Value="workspace,web" />
      <Property Id="Microsoft.VisualStudio.Services.GitHubFlavoredMarkdown" Value="true" />
    </Properties>
  </Metadata>
  <Installation>
    <InstallationTarget Id="Microsoft.VisualStudio.Code"/>
  </Installation>
  <Dependencies/>
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true" />
    <Asset Type="Microsoft.VisualStudio.Services.Content.Details" Path="extension/README.md" Addressable="true" />
    <Asset Type="Microsoft.VisualStudio.Services.Content.Changelog" Path="extension/CHANGELOG.md" Addressable="true" />
  </Assets>
</PackageManifest>
'''


def vsix():
    pkg = json.loads(read(os.path.join(VSCODE, 'package.json')))
    manifest = vsix_manifest(pkg)
    emit(os.path.join(VSCODE, '.vsixmanifest'), manifest)
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w', zipfile.ZIP_DEFLATED) as z:
        def add(name, data):
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            z.writestr(info, data)
        add('extension.vsixmanifest', manifest)
        add('[Content_Types].xml', CONTENT_TYPES)
        for name in VSIX_FILES:
            path = os.path.join(VSCODE, name)
            with open(path, 'rb') as f:
                add('extension/' + name, f.read())
    out = os.path.join(VSCODE, 'fh-%s.vsix' % pkg['version'])
    for old in os.listdir(VSCODE):
        if old.endswith('.vsix') and os.path.join(VSCODE, old) != out:
            stale.append(rel(os.path.join(VSCODE, old)) + ' (removed)')
            if not check_only:
                os.remove(os.path.join(VSCODE, old))
    emit(out, buf.getvalue())


def main():
    data = build_data()
    sublime_syntax(data)
    sublime_completions(data)
    vscode(data)
    vim(data)
    if not check_only or not stale:
        vsix()  # packages the files written above
    if check_only and stale:
        print('out of date (run python3 tools/gen_editor_support.py):')
        for path in stale:
            print('  ' + path)
        return 1
    for path in stale:
        print('updated ' + path)
    return 0


if __name__ == '__main__':
    sys.exit(main())
