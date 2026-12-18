// Runs inside VS Code's extension host (see run.sh) and checks the FH
// extension's completions and hovers through the same commands the editor
// uses. No test framework: an exception fails the run.
'use strict';

const assert = require('assert');
const vscode = require('vscode');

async function open(content) {
    const doc = await vscode.workspace.openTextDocument({ language: 'fh', content });
    await vscode.window.showTextDocument(doc);
    return doc;
}

async function completeAtEnd(content) {
    const doc = await open(content);
    const end = doc.lineAt(doc.lineCount - 1).range.end;
    const list = await vscode.commands.executeCommand(
        'vscode.executeCompletionItemProvider', doc.uri, end);
    const byLabel = new Map();
    for (const item of list.items) {
        const label = typeof item.label === 'string' ? item.label : item.label.label;
        byLabel.set(label, item);
    }
    return byLabel;
}

async function hoverAt(content, needle, offset = 0) {
    const doc = await open(content);
    const pos = doc.positionAt(content.indexOf(needle) + offset);
    const hovers = await vscode.commands.executeCommand(
        'vscode.executeHoverProvider', doc.uri, pos);
    return hovers.map((h) => h.contents.map((c) => (typeof c === 'string' ? c : c.value)).join('\n'))
        .join('\n');
}

const tests = {
    async 'math. lists its functions with signatures'() {
        const items = await completeAtEnd('fn main() {\n    let y = math.si');
        assert.ok(items.has('sin'), 'sin offered');
        assert.strictEqual(items.get('sin').detail, 'math.sin(x)');
        assert.ok(items.has('floor') && items.has('random'));
        assert.ok(!items.has('math_sin'), 'flat names not offered after math.');
    },
    async 'io. offers io functions and the tar namespace'() {
        const items = await completeAtEnd('io.');
        assert.ok(items.has('open') && items.has('tar'));
        assert.strictEqual(items.get('tar').kind, vscode.CompletionItemKind.Module);
    },
    async 'io.tar. lists the tar functions'() {
        const items = await completeAtEnd('let t = io . tar.o');
        assert.strictEqual(items.get('open').detail, 'io.tar.open(path[, mode])');
        assert.ok(items.has('write_header'));
    },
    async 'net. offers its functions and the packet, schema and history namespaces'() {
        const items = await completeAtEnd('let s = net.');
        assert.ok(items.has('host') && items.has('poll'));
        for (const family of ['packet', 'schema', 'history'])
            assert.strictEqual(items.get(family).kind, vscode.CompletionItemKind.Module);
        const packet = await completeAtEnd('net . packet.wr');
        assert.strictEqual(packet.get('write_bits').detail, 'net.packet.write_bits(packet, value, bits)');
    },
    async 'string. and json. and os.'() {
        assert.ok((await completeAtEnd('string.')).has('starts_with'));
        assert.ok((await completeAtEnd('json.')).has('stringify'));
        assert.ok((await completeAtEnd('os.')).has('getOS'));
    },
    async 'a field named math is not the namespace'() {
        assert.ok(!(await completeAtEnd('obj.math.')).has('sin'));
    },
    async 'nothing inside comments and strings'() {
        assert.ok(!(await completeAtEnd('# math.')).has('sin'));
        assert.ok(!(await completeAtEnd('let s = "math.')).has('sin'));
    },
    async 'built-ins and namespaces elsewhere'() {
        const items = await completeAtEnd('let x = str');
        assert.ok(items.has('string_split') && items.has('string') && items.has('print'));
        assert.strictEqual(items.get('string').kind, vscode.CompletionItemKind.Module);
    },
    async 'hover on a namespaced function'() {
        const text = await hoverAt('let y = math.sin(1);', 'sin', 1);
        assert.ok(text.includes('math.sin(x)'), text);
        assert.ok(text.includes('Trigonometric'), text);
        assert.ok(text.includes('Same function as `math_sin`'), text);
    },
    async 'hover on a flat name'() {
        const text = await hoverAt('let y = math_random(1, 6);', 'math_random', 2);
        assert.ok(text.includes('math_random(min, max)'), text);
        assert.ok(text.includes('Same function as `math.random`'), text);
    },
    async 'hover on io.tar.open and on a namespace'() {
        assert.ok((await hoverAt('io.tar.open("a.tar");', 'open', 1)).includes('io.tar.open(path[, mode])'));
        assert.ok((await hoverAt('json.parse(s);', 'json', 1)).includes('Namespace `json`'));
    },
    async 'no hover on fields of other objects'() {
        assert.strictEqual(await hoverAt('obj.sin(1);', 'sin', 1), '');
    },
};

async function run() {
    const ext = vscode.extensions.all.find((e) => e.packageJSON.name === 'fh');
    assert.ok(ext, 'FH extension loaded');
    await ext.activate();
    let failed = 0;
    for (const [name, test] of Object.entries(tests)) {
        try {
            await test();
            console.log('PASS ' + name);
        } catch (err) {
            failed++;
            console.log('FAIL ' + name + '\n  ' + (err && err.message));
        }
    }
    console.log(failed ? failed + ' failed' : 'all ' + Object.keys(tests).length + ' passed');
    if (failed)
        throw new Error(failed + ' test(s) failed');
}

module.exports = { run };
