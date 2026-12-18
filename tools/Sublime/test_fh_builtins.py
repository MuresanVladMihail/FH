#!/usr/bin/env python3
"""Check the logic of FH/fh_builtins.py outside Sublime Text.

Sublime has no headless mode, so this replaces the sublime and
sublime_plugin modules with small stand-ins and drives the plugin's
completion and hover handlers directly:

    python3 tools/Sublime/test_fh_builtins.py

It checks the plugin's own logic, not Sublime's rendering of the results.
"""

import os
import re
import sys
import types

PACKAGE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'FH')


class Region:
    def __init__(self, a, b):
        self.a, self.b = a, b

    def begin(self):
        return min(self.a, self.b)


class CompletionItem:
    def __init__(self, trigger, annotation='', completion='', completion_format=0, kind=None, details=''):
        self.trigger, self.annotation, self.completion = trigger, annotation, completion
        self.kind, self.details = kind, details


class CompletionList:
    def __init__(self, completions=None, flags=0):
        self.completions, self.flags = completions or [], flags


def load_resource(name):
    assert name.startswith('Packages/FH/'), name
    with open(os.path.join(PACKAGE, name[len('Packages/FH/'):]), encoding='utf-8') as f:
        return f.read()


sublime = types.ModuleType('sublime')
sublime.Region = Region
sublime.CompletionItem = CompletionItem
sublime.CompletionList = CompletionList
sublime.load_resource = load_resource
sublime.COMPLETION_FORMAT_SNIPPET = 1
sublime.KIND_FUNCTION = ('function', 'f', 'Function')
sublime.KIND_NAMESPACE = ('namespace', 'n', 'Namespace')
sublime.INHIBIT_WORD_COMPLETIONS = 8
sublime.INHIBIT_EXPLICIT_COMPLETIONS = 16
sublime.HOVER_TEXT = 1
sublime.HIDE_ON_MOUSE_MOVE_AWAY = 2
sublime_plugin = types.ModuleType('sublime_plugin')
sublime_plugin.EventListener = object
sys.modules['sublime'] = sublime
sys.modules['sublime_plugin'] = sublime_plugin
sys.path.insert(0, PACKAGE)
import fh_builtins  # noqa: E402


class View:
    """Single-line view. A '#' starts a comment and quotes a string."""

    def __init__(self, text):
        self.text = text
        self.popup = None

    def match_selector(self, pt, selector):
        before = self.text[:pt]
        return '#' not in before and before.count('"') % 2 == 0

    def substr(self, region):
        return self.text[region.a:region.b]

    def line(self, pt):
        return Region(0, len(self.text))

    def word(self, pt):
        for m in re.finditer(r'\w+', self.text):
            if m.start() <= pt <= m.end():
                return Region(m.start(), m.end())
        return Region(pt, pt)

    def show_popup(self, content, flags, location, max_width=320):
        self.popup = content


listener = fh_builtins.FhBuiltinsListener()


def complete(text):
    result = listener.on_query_completions(View(text), '', [len(text)])
    return {} if result is None else {c.trigger: c for c in result.completions}


def hover(text, needle, offset=1):
    view = View(text)
    listener.on_hover(view, text.index(needle) + offset, sublime.HOVER_TEXT)
    return view.popup or ''


def test_namespace_fields():
    items = complete('let y = math.si')
    assert items['sin'].annotation == 'math.sin(x)'
    assert items['sin'].completion == 'sin($0)'
    assert 'Trigonometric' in items['sin'].details
    assert 'math_sin' not in items


def test_io_and_tar():
    items = complete('io.')
    assert 'open' in items and items['tar'].kind == sublime.KIND_NAMESPACE
    items = complete('io . tar.o')
    assert items['open'].annotation == 'io.tar.open(path[, mode])'


def test_net_and_its_families():
    items = complete('let s = net.')
    assert items['host'].annotation == 'net.host(options)'
    for family in ('packet', 'schema', 'history'):
        assert items[family].kind == sublime.KIND_NAMESPACE and items[family].completion == family + '.'
    assert 'packet_new' not in items
    items = complete('net . packet.wr')
    assert items['write_bits'].annotation == 'net.packet.write_bits(packet, value, bits)'
    assert 'net.history.read(history, packet, items)' in hover('net.history.read(h, p, m);', 'read')
    assert 'Namespace <code>net.packet</code>' in hover('net.packet.new();', 'packet')
    assert complete('session.net.') == {}


def test_not_a_namespace():
    assert complete('obj.math.') == {}
    assert complete('# math.') == {}
    assert complete('let s = "math.') == {}
    assert complete('let x = str') == {}   # plain words: the completions file


def test_hover():
    assert 'math.sin(x)' in hover('let y = math.sin(1);', 'sin')
    assert 'Same function as <code>math_sin</code>' in hover('math.sin(1);', 'sin')
    assert 'math_random(min, max)' in hover('math_random(1, 6);', 'math_random')
    assert 'io.tar.open(path[, mode])' in hover('io.tar.open("a");', 'open')
    assert 'Namespace <code>json</code>' in hover('json.parse(s);', 'json')
    assert hover('obj.sin(1);', 'sin') == ''


def test_completions_file():
    import json
    completions = json.loads(load_resource('Packages/FH/FH.sublime-completions'))['completions']
    triggers = {c['trigger']: c for c in completions}
    assert 'Also <code>math.sin</code>' in triggers['math_sin']['details']
    assert triggers['fn']['kind'][0] == 'snippet'


if __name__ == '__main__':
    failed = 0
    for name, fn in list(globals().items()):
        if name.startswith('test_'):
            try:
                fn()
                print('PASS', name)
            except AssertionError as e:
                failed += 1
                print('FAIL', name, e)
    sys.exit(1 if failed else 0)
