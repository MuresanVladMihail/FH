// Completions and hover documentation for the FH built-ins.
//
// The data in builtins.json is generated from src/c_funcs.c and docs/doc.mkd
// by tools/gen_editor_support.py; do not edit it by hand.
'use strict';

const vscode = require('vscode');
const data = require('./builtins.json');

// The namespace written just before the caret: "math." or "io.tar.", with the
// field typed so far. The longer names come first so io.tar wins over io, and
// a name that is itself a field (obj.math.) is not a namespace.
const NAMESPACE_NAMES = Object.keys(data.namespaces)
    .sort((a, b) => b.length - a.length)
    .map((ns) => ns.split('.').join('\\s*\\.\\s*'))
    .join('|');
const NAMESPACE_BEFORE = new RegExp('(?<![.\\w])(' + NAMESPACE_NAMES + ')\\s*\\.\\s*(\\w*)$');
const NAMESPACE_BEFORE_WORD = new RegExp('(?<![.\\w])(' + NAMESPACE_NAMES + ')\\s*\\.\\s*$');

// The namespaces inside another one: tar in io; packet, schema, history in net.
function familiesOf(ns) {
    return Object.keys(data.namespaces)
        .filter((name) => name.startsWith(ns + '.') && !name.slice(ns.length + 1).includes('.'))
        .map((name) => name.slice(ns.length + 1));
}
const WORD = /[A-Za-z_][A-Za-z0-9_]*/;

const KIND = vscode.CompletionItemKind;

function normalize(ns) {
    return ns.replace(/\s+/g, '');
}

// True when the caret is inside a string or after a # comment on this line.
function inStringOrComment(prefix) {
    let quote = null;
    for (let i = 0; i < prefix.length; i++) {
        const c = prefix[i];
        if (quote) {
            if (c === '\\') i++;
            else if (c === quote) quote = null;
        } else if (c === '"' || c === "'") {
            quote = c;
        } else if (c === '#') {
            return true;
        }
    }
    return quote !== null;
}

function documentation(name, dotted) {
    const fn = data.functions[name];
    const sigs = dotted ? fn.namespaced_signatures : fn.signatures;
    const md = new vscode.MarkdownString();
    md.appendCodeblock(sigs.join('\n'), 'fh');
    md.appendMarkdown(fn.doc);
    if (fn.namespaced) {
        const other = dotted ? name : fn.namespaced;
        md.appendMarkdown('\n\nSame function as `' + other + '`.');
    }
    return md;
}

function functionItem(label, name, dotted) {
    const fn = data.functions[name];
    const item = new vscode.CompletionItem(label, KIND.Function);
    item.detail = (dotted ? fn.namespaced_signatures : fn.signatures)[0];
    item.documentation = documentation(name, dotted);
    item.insertText = new vscode.SnippetString(label + '($0)');
    return item;
}

function namespaceItem(label, ns) {
    const item = new vscode.CompletionItem(label, KIND.Module);
    const fields = Object.keys(data.namespaces[ns]);
    item.detail = ns + ' (FH standard library)';
    item.documentation = new vscode.MarkdownString(
        'Namespace `' + ns + '`: ' + fields.map((f) => '`' + f + '`').join(', ') + '.');
    return item;
}

function namespaceCompletions(ns) {
    const items = Object.entries(data.namespaces[ns])
        .map(([field, name]) => functionItem(field, name, true));
    for (const family of familiesOf(ns))
        items.push(namespaceItem(family, ns + '.' + family));
    return items;
}

function globalCompletions() {
    const items = Object.keys(data.functions).map((name) => functionItem(name, name, false));
    for (const ns of Object.keys(data.namespaces)) {
        if (!ns.includes('.'))
            items.push(namespaceItem(ns, ns));
    }
    return items;
}

const completionProvider = {
    provideCompletionItems(document, position) {
        const prefix = document.lineAt(position.line).text.slice(0, position.character);
        if (inStringOrComment(prefix))
            return undefined;
        const m = NAMESPACE_BEFORE.exec(prefix);
        if (m)
            return new vscode.CompletionList(namespaceCompletions(normalize(m[1])), false);
        // A field of some other map or object: not ours to complete.
        if (/\.\s*\w*$/.test(prefix))
            return undefined;
        return globalCompletions();
    },
};

const hoverProvider = {
    provideHover(document, position) {
        const range = document.getWordRangeAtPosition(position, WORD);
        if (!range)
            return undefined;
        const word = document.getText(range);
        const before = document.lineAt(position.line).text.slice(0, range.start.character);
        const m = NAMESPACE_BEFORE_WORD.exec(before);
        if (m) {
            const name = data.namespaces[normalize(m[1])][word];
            if (name)
                return new vscode.Hover(documentation(name, true), range);
            if (familiesOf(normalize(m[1])).includes(word))
                return new vscode.Hover(namespaceItem(word, normalize(m[1]) + '.' + word).documentation, range);
            return undefined;
        }
        if (/\.\s*$/.test(before))
            return undefined;   // a field of something else
        if (data.functions[word])
            return new vscode.Hover(documentation(word, false), range);
        if (data.namespaces[word])
            return new vscode.Hover(namespaceItem(word, word).documentation, range);
        return undefined;
    },
};

function activate(context) {
    const selector = { language: 'fh' };
    context.subscriptions.push(
        vscode.languages.registerCompletionItemProvider(selector, completionProvider, '.'),
        vscode.languages.registerHoverProvider(selector, hoverProvider));
}

function deactivate() {}

module.exports = { activate, deactivate };
