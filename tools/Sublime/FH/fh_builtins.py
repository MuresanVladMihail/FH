# Completions and hover documentation for the FH built-ins.
#
# Sublime matches a completion against the word before the caret, and "." is
# a word separator, so a static "math.sin" completion would replace only the
# "si" being typed. This plugin looks at the namespace before the caret
# instead and offers just its fields: after "math." it lists sin, cos, ...
#
# fh_builtins.json is generated from src/c_funcs.c and docs/doc.mkd by
# tools/gen_editor_support.py; do not edit it by hand.

import html
import json
import re

import sublime
import sublime_plugin

# The longer names come first so io.tar wins over io, and a name that is
# itself a field (obj.math.) is not a namespace.
NAMESPACE_NAMES = (r'io\s*\.\s*tar|net\s*\.\s*packet|net\s*\.\s*schema|net\s*\.\s*history'
                   r'|math|io|string|os|json|net')
NAMESPACE_BEFORE = re.compile(r'(?<![.\w])(' + NAMESPACE_NAMES + r')\s*\.\s*\w*$')
NAMESPACE_BEFORE_WORD = re.compile(r'(?<![.\w])(' + NAMESPACE_NAMES + r')\s*\.\s*$')
SELECTOR = 'source.fh - comment - string'

_data = None


def data():
    global _data
    if _data is None:
        _data = json.loads(sublime.load_resource('Packages/FH/fh_builtins.json'))
    return _data


def normalize(ns):
    return re.sub(r'\s+', '', ns)


def line_before(view, pt):
    return view.substr(sublime.Region(view.line(pt).begin(), pt))


def popup_html(name, dotted):
    fn = data()['functions'][name]
    sigs = fn['namespaced_signatures'] if dotted else fn['signatures']
    body = ''.join('<code>%s</code><br>' % html.escape(s, quote=False) for s in sigs)
    body += '<p>%s</p>' % fn['doc_html']
    if fn.get('namespaced'):
        other = name if dotted else fn['namespaced']
        body += '<p>Same function as <code>%s</code>.</p>' % other
    return '<body id="fh-builtin">%s</body>' % body


def families_of(ns):
    """The namespaces inside another one: tar in io; packet, schema, history in net."""
    return [name[len(ns) + 1:] for name in data()['namespaces']
            if name.startswith(ns + '.') and '.' not in name[len(ns) + 1:]]


def namespace_html(ns):
    fields = ', '.join('<code>%s</code>' % f for f in data()['namespaces'][ns])
    return '<body id="fh-builtin"><p>Namespace <code>%s</code>: %s.</p></body>' % (ns, fields)


class FhBuiltinsListener(sublime_plugin.EventListener):

    def on_query_completions(self, view, prefix, locations):
        pt = locations[0]
        if not view.match_selector(pt, SELECTOR):
            return None
        m = NAMESPACE_BEFORE.search(line_before(view, pt))
        if not m:
            return None
        ns = normalize(m.group(1))
        items = []
        for field, name in data()['namespaces'][ns].items():
            fn = data()['functions'][name]
            items.append(sublime.CompletionItem(
                field,
                annotation=fn['namespaced_signatures'][0],
                completion=field + '($0)',
                completion_format=sublime.COMPLETION_FORMAT_SNIPPET,
                kind=sublime.KIND_FUNCTION,
                details=fn['doc_html'].split('<br>')[0]))
        for family in families_of(ns):
            full = ns + '.' + family
            items.append(sublime.CompletionItem(
                family,
                annotation=full,
                completion=family + '.',
                kind=sublime.KIND_NAMESPACE,
                details=', '.join(data()['namespaces'][full])))
        return sublime.CompletionList(
            items, sublime.INHIBIT_WORD_COMPLETIONS | sublime.INHIBIT_EXPLICIT_COMPLETIONS)

    def on_hover(self, view, point, hover_zone):
        if hover_zone != sublime.HOVER_TEXT or not view.match_selector(point, SELECTOR):
            return
        region = view.word(point)
        word = view.substr(region)
        before = line_before(view, region.begin())
        m = NAMESPACE_BEFORE_WORD.search(before)
        content = None
        if m:
            ns = normalize(m.group(1))
            name = data()['namespaces'][ns].get(word)
            if name:
                content = popup_html(name, True)
            elif word in families_of(ns):
                content = namespace_html(ns + '.' + word)
        elif not re.search(r'\.\s*$', before):
            if word in data()['functions']:
                content = popup_html(word, False)
            elif word in data()['namespaces']:
                content = namespace_html(word)
        if content:
            view.show_popup(content, sublime.HIDE_ON_MOUSE_MOVE_AWAY, point, max_width=640)
