/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Run with node: the Copy and Copy as Markdown buttons on a ticket's
 * description, wired by wireContentCopy() in data/static/venture.js.
 *
 * Each case drives the real click handler against a card just large
 * enough for it: what each button copies, the fallback over plain http
 * where navigator.clipboard does not exist, the fallback when the
 * clipboard API refuses, and an honest "Copy failed" when both do. A
 * grep for the attribute would pass with every one of these broken.
 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const SOURCE = '# Plan\n\n<script>alert(1)</script> & `code`\r\n';
const SHOWN = 'Plan\n\n<script>alert(1)</script> & code\n';

function element(tag) {
    return {
        tag, children: [], attrs: {}, style: {}, text: '',
        setAttribute(name, value) { this.attrs[name] = String(value); },
        getAttribute(name) { return name in this.attrs ? this.attrs[name] : null; },
        appendChild(child) { this.children.push(child); child.parentNode = this; },
        removeChild(child) { this.children = this.children.filter((c) => c !== child); child.parentNode = null; },
        set textContent(value) { this.text = value; },
        get textContent() { return this.text; }
    };
}

/*
 * One scenario. @clipboard is 'none' (no API: plain http), 'ok' or
 * 'refuse'; @exec is what document.execCommand('copy') answers.
 */
async function scenario(kind, clipboard, exec) {
    let listener = null;
    const timers = [];
    const written = [];
    const executed = [];
    const toasts = element('div');
    const focused = [];

    const template = { content: { textContent: SOURCE } };
    /* One numbered item: its "1." is a ::marker, outside innerText. */
    const item = { marks: [],
        insertBefore(mark) { this.marks.unshift(mark); mark.parentNode = item; },
        removeChild(mark) { this.marks = this.marks.filter((m) => m !== mark); } };
    item.parentNode = { tagName: 'OL', start: 1, children: [item] };
    const body = {
        item,
        querySelectorAll(selector) { return selector === 'li' ? [item] : []; },
        get innerText() { return item.marks.map((m) => m.textContent).join('') + SHOWN + '\n\n'; }
    };
    const card = {
        querySelector(selector) {
            if (selector === 'template[data-copy-source]') return template;
            if (selector === '.card-body') return body;
            return null;
        }
    };
    const button = element('button');
    button.textContent = kind === 'markdown' ? 'Copy as Markdown' : 'Copy';
    button.setAttribute('data-copy-content', kind);
    button.closest = (selector) => {
        if (selector === '[data-copy-content]') return button;
        if (selector === '.card') return card;
        return null;
    };
    button.focus = () => focused.push(button);

    const document = {
        readyState: 'loading',
        activeElement: button,
        body: element('body'),
        addEventListener(name, callback) { if (name === 'click') listener = callback; },
        querySelector(selector) { return selector === '.toasts' ? toasts : null; },
        createElement(tag) {
            const made = element(tag);
            made.select = () => { made.selected = true; };
            return made;
        },
        execCommand(command) {
            const area = document.body.children.find((c) => c.tag === 'textarea');
            executed.push({ command, value: area && area.value, selected: area && area.selected });
            return exec;
        }
    };
    const navigator = {};
    if (clipboard !== 'none') {
        navigator.clipboard = {
            writeText(value) {
                written.push(value);
                return clipboard === 'ok' ? Promise.resolve() : Promise.reject(new Error('denied'));
            }
        };
    }
    const window = {
        location: { href: 'http://fixture/e/ticket/1' },
        matchMedia: () => ({ matches: false }),
        setTimeout(fn, ms) { timers.push({ fn, ms }); return timers.length; },
        clearTimeout() {}
    };
    const context = { window, document, navigator };
    const source = fs.readFileSync('data/static/venture.js', 'utf8')
        .replace('window.venture = {', 'window.testWireContentCopy = wireContentCopy; window.venture = {');
    vm.runInNewContext(source, context);
    window.testWireContentCopy();
    assert.ok(listener, 'the copy handler is delegated from the document');

    let prevented = false;
    listener({ target: { closest: button.closest }, preventDefault() { prevented = true; } });
    await new Promise((resolve) => setImmediate(resolve));
    assert.ok(prevented);

    /* The markers written in for the read are gone again. */
    assert.equal(item.marks.length, 0);

    return { button, written, executed, toasts, timers, document, focused };
}

function expected(kind) {
    /* Markdown is the source exactly, carriage return and all; text is
     * what the card shows, with the layout's trailing breaks dropped. */
    return kind === 'markdown' ? SOURCE : '1. ' + SHOWN.replace(/\s+$/, '');
}

(async () => {
    for (const kind of ['markdown', 'text']) {
        const label = kind === 'markdown' ? 'Copy as Markdown' : 'Copy';

        /* A secure context: the clipboard API, and nothing else. */
        let r = await scenario(kind, 'ok', false);
        assert.deepEqual(r.written, [expected(kind)]);
        assert.equal(r.executed.length, 0);
        assert.equal(r.button.textContent, 'Copied');
        const restore = r.timers.find((t) => t.ms === 1500);
        assert.ok(restore, 'the confirmation is undone after 1.5 s');
        restore.fn();
        assert.equal(r.button.textContent, label);

        /* Plain http on a tailnet: no clipboard API, so the textarea. */
        r = await scenario(kind, 'none', true);
        assert.equal(r.written.length, 0);
        assert.deepEqual(r.executed, [{ command: 'copy', value: expected(kind), selected: true }]);
        assert.equal(r.button.textContent, 'Copied');
        assert.equal(r.document.body.children.length, 0, 'the textarea is removed');
        assert.equal(r.focused.length, 1, 'the focus goes back to the button');
        assert.equal(r.toasts.children.length, 0);

        /* The API exists and refuses: the textarea is tried as well. */
        r = await scenario(kind, 'refuse', true);
        assert.deepEqual(r.written, [expected(kind)]);
        assert.equal(r.executed.length, 1);
        assert.equal(r.button.textContent, 'Copied');

        /* Both fail: say so, on the button and in an announced toast. */
        r = await scenario(kind, 'none', false);
        assert.equal(r.button.textContent, 'Copy failed');
        assert.equal(r.toasts.children.length, 1);
        assert.match(r.toasts.children[0].className, /negative/);
        assert.equal(r.toasts.children[0].attrs.role, 'alert');
        r.timers.find((t) => t.ms === 1500).fn();
        assert.equal(r.button.textContent, label);
    }

    console.log('content copy: 8 scenarios ok');
})().catch((error) => {
    console.error(error);
    process.exit(1);
});
