/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The ticket board's Move, Assign and drag, run from the shipped script over
 * a small DOM: a press must redraw one card and never navigate the page. */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

/* Just enough of a DOM for the selectors the board uses: tag, .class,
 * [name], [name="value"], descendant and child combinators. */
class Node {
    constructor(tag, attributes, children) {
        this.tag = tag; this.attributes = {...attributes}; this.children = []; this.parentNode = null;
        this.listeners = {}; this.text = ''; this.inert = false; this.dataset = {};
        for (const [name, value] of Object.entries(this.attributes))
            if (name.startsWith('data-')) this.dataset[name.slice(5)] = value;
        (children || []).forEach(child => this.appendChild(child));
        this.classList = {add() {}, remove() {}};
    }
    get className() { return this.attributes.class || ''; }
    set className(value) { this.attributes.class = value; }
    get textContent() { return this.text + this.children.map(c => c.textContent).join(''); }
    set textContent(value) { this.children = []; this.text = value; }
    get innerHTML() { return this.textContent; }
    set innerHTML(value) { this.textContent = value; }
    getAttribute(name) { return name in this.attributes ? this.attributes[name] : null; }
    hasAttribute(name) { return name in this.attributes; }
    setAttribute(name, value) { this.attributes[name] = String(value); }
    removeAttribute(name) { delete this.attributes[name]; }
    addEventListener(name, callback) { (this.listeners[name] = this.listeners[name] || []).push(callback); }
    appendChild(child) { return this.insertBefore(child, null); }
    insertBefore(child, next) {
        child.remove();
        const at = next ? this.children.indexOf(next) : this.children.length;
        assert.notEqual(at, -1, 'insertBefore a node that is not a child');
        this.children.splice(at, 0, child); child.parentNode = this; return child;
    }
    remove() { if (this.parentNode) { this.parentNode.children.splice(this.parentNode.children.indexOf(this), 1); this.parentNode = null; } }
    sibling(step) { return this.parentNode ? this.parentNode.children[this.parentNode.children.indexOf(this) + step] || null : null; }
    get nextElementSibling() { return this.sibling(1); }
    get nextSibling() { return this.sibling(1); }
    get previousElementSibling() { return this.sibling(-1); }
    contains(node) { for (; node; node = node.parentNode) if (node === this) return true; return false; }
    simple(selector) {
        const tag = /^[a-z]+/.exec(selector);
        if (tag && tag[0] !== this.tag) return false;
        for (const [, name] of selector.matchAll(/\.([\w-]+)/g)) if (!this.className.split(' ').includes(name)) return false;
        for (const [, name, , value] of selector.matchAll(/\[([\w-]+)(="?([^"\]]*)"?)?\]/g))
            if (!(name in this.attributes) || (value !== undefined && this.attributes[name] !== value)) return false;
        return true;
    }
    matches(selector) {
        const parts = selector.split(/\s+(?![^[]*\])/);
        if (!this.simple(parts.pop())) return false;
        if (!parts.length) return true;
        if (parts[parts.length - 1] === '>') { parts.pop(); return !!this.parentNode && this.parentNode.matches(parts.join(' ')); }
        for (let up = this.parentNode; up; up = up.parentNode) if (up.matches(parts.join(' '))) return true;
        return false;
    }
    closest(selector) { for (let node = this; node; node = node.parentNode) if (node.matches(selector)) return node; return null; }
    querySelectorAll(selector) { return this.children.flatMap(c => [...(c.matches(selector) ? [c] : []), ...c.querySelectorAll(selector)]); }
    querySelector(selector) { return this.querySelectorAll(selector)[0] || null; }
    focus(options) { Node.document.activeElement = this; this.focused = options; }
    clone() { const copy = new Node(this.tag, this.attributes, this.children.map(c => c.clone())); copy.text = this.text; return copy; }
}
const el = (tag, attributes, ...children) => new Node(tag, attributes, children);

function card(id, who, status) {
    const name = el('span', {class: 'who'}); name.text = who;
    const select = el('select', {name: 'status', 'data-no-picker': ''}); select.value = status;
    const form = (verb, ...inside) => el('form', {method: 'post', action: `/tickets/${id}/${verb}`, class: `ticket-${verb}`},
        ...inside, el('button', {type: 'submit'}));
    return el('article', {'data-ticket': String(id)}, name, form('move', select), form('assign'));
}
/* columns: {nick: [[id, who], ...]} */
function page(columns, summary) {
    const subtitle = el('span', {class: 'subtitle'}); subtitle.text = summary;
    return el('body', {}, el('div', {class: 'page-title'}, subtitle),
        el('div', {'data-board': ''}, ...Object.entries(columns).map(([nick, cards]) =>
            el('section', {class: 'board-column'}, el('span', {class: 'count'}),
                el('div', {'data-drop': nick}, ...(cards.length ? cards.map(([id, who]) => card(id, who, nick))
                    : [el('p', {class: 'board-empty'})]))))));
}
const layout = body => Object.fromEntries(body.querySelectorAll('[data-drop]').map(column =>
    [column.dataset.drop, column.querySelectorAll('[data-ticket]').map(c => `${c.dataset.ticket}:${c.querySelector('.who').text}`).join(' ')]));
const settle = async () => { for (let i = 0; i < 5; i++) await new Promise(resolve => setImmediate(resolve)); };

function open(columns) {
    const body = page(columns, '3 open');
    const document = {readyState: 'loading', body, activeElement: body, addEventListener() {},
        querySelector: s => body.querySelector(s), querySelectorAll: s => body.querySelectorAll(s),
        createElement: tag => el(tag, {}), importNode: node => node.clone()};
    Node.document = document;
    const t = {body, document, requests: [], navigations: [], board: body.querySelector('[data-board]')};
    const location = {href: 'http://fixture/tickets?assignee=ox', assign: to => t.navigations.push(to), reload: () => t.navigations.push('reload')};
    const fetch = (url, init) => new Promise((resolve, reject) => t.requests.push({url, init, resolve, reject}));
    const window = {fetch, location, setTimeout() {}, clearTimeout() {}, matchMedia: () => ({matches: false})};
    const source = fs.readFileSync('data/static/venture.js', 'utf8')
        /* The board is wired inside init(): hand it out and wire nothing else. */
        .replace('function init() {', 'function init() { window.testWireBoard = wireBoard; return;')
        .replace('window.venture = {', 'window.testInit = init; window.venture = {');
    vm.runInNewContext(source, {window, document, fetch, URLSearchParams, Error, Promise,
        HTMLFormElement: Node, FormData: class { constructor(form) { return form.querySelectorAll('select').map(s => [s.getAttribute('name'), s.value]); } },
        DOMParser: class { parseFromString(fresh) { return fresh; } }});
    window.testInit();
    window.testWireBoard(body);
    t.card = id => body.querySelector(`[data-ticket="${id}"]`);
    t.toasts = () => body.querySelectorAll('.toast').map(x => x.textContent).join('|');
    t.press = (id, verb) => {
        const event = {target: t.card(id).querySelector(`.ticket-${verb}`), prevented: false, preventDefault() { this.prevented = true; }};
        t.board.listeners.submit.forEach(callback => callback(event));
        return event;
    };
    t.drag = (id, nick) => {
        const transfer = {setData() {}};
        const send = (name, target) => t.board.listeners[name].forEach(callback => callback({target, dataTransfer: transfer, preventDefault() {}}));
        send('dragstart', t.card(id)); send('drop', body.querySelector(`[data-drop="${nick}"]`)); send('dragend', t.card(id));
    };
    t.answer = async (n, reply) => { t.requests[n].resolve({ok: true, redirected: false, text: async () => '', ...reply}); await settle(); };
    return t;
}
const START = {todo: [[1, 'ann'], [2, 'ann']], doing: [[3, 'ann']], done: []};

async function moves_one_card() {
    const t = open(START), other = t.card(2);
    t.card(1).querySelector('select').value = 'done';
    assert.equal(t.press(1, 'move').prevented, true, 'the page-wide handler must not also post it');
    assert.equal(t.requests[0].url, '/tickets/1/move');
    assert.equal(String(t.requests[0].init.body), 'status=done&async=1');
    assert.equal(t.card(1).inert, true);
    t.press(1, 'assign');
    assert.equal(t.requests.length, 1, 'a card being saved takes no second write');
    await t.answer(0, {});
    assert.equal(t.requests[1].url, 'http://fixture/tickets?assignee=ox', 'the filters are kept');
    await t.answer(1, {text: async () => page({todo: [[2, 'ann']], doing: [[3, 'ann']], done: [[1, 'ann']]}, '2 open')});
    assert.deepEqual(layout(t.body), {todo: '2:ann', doing: '3:ann', done: '1:ann'});
    assert.deepEqual(t.body.querySelectorAll('.count').map(c => c.text), ['1', '1', '1']);
    assert.equal(t.body.querySelectorAll('.board-empty').length, 0);
    assert.equal(t.body.querySelector('.subtitle').text, '2 open');
    assert.equal(t.card(2), other, 'another card is not redrawn');
    assert.equal(t.card(1).inert, false);
    assert.equal(t.document.activeElement.parentNode.getAttribute('action'), '/tickets/1/move');
    assert.deepEqual(t.navigations, []);
}
async function assigns_in_place() {
    const t = open(START);
    t.press(1, 'assign');
    await t.answer(0, {});
    await t.answer(1, {text: async () => page({...START, todo: [[1, 'ben'], [2, 'ann']]}, '3 open')});
    assert.deepEqual(layout(t.body), {todo: '1:ben 2:ann', doing: '3:ann', done: ''}, 'it keeps its place in the column');
    assert.deepEqual(t.navigations, []);
}
async function leaves_a_filtered_view() {
    const t = open(START);
    t.press(3, 'assign');
    await t.answer(0, {});
    await t.answer(1, {text: async () => page({...START, doing: []}, '2 open')});
    assert.deepEqual(layout(t.body), {todo: '1:ann 2:ann', doing: '', done: ''});
    assert.match(t.toasts(), /no longer matches/);
    assert.equal(t.body.querySelectorAll('.board-empty').length, 2);
}
async function refusals() {
    const t = open(START);
    t.press(1, 'assign');
    await t.answer(0, {ok: false, text: async () => JSON.stringify({message: 'assignee: not a member'})});
    assert.match(t.toasts(), /not a member/);
    assert.equal(t.requests.length, 1);
    assert.equal(t.card(1).inert, false, 'a refused card can be tried again');
    t.press(1, 'assign');
    t.requests[1].reject(new Error('lost')); await settle();
    assert.match(t.toasts(), /could not be confirmed/i, 'a lost reply is uncertain, not a failure');
    t.press(1, 'assign');
    await t.answer(2, {});
    await t.answer(3, {ok: false});
    assert.match(t.toasts(), /was saved, but/);
    assert.equal(t.card(1).inert, false);
    assert.deepEqual(t.navigations, []);
    t.press(1, 'assign');
    await t.answer(4, {redirected: true, url: '/login'});
    assert.deepEqual(t.navigations, ['/login'], 'a session that ended goes to sign in');
}
async function drags() {
    const t = open(START);
    t.drag(1, 'done');
    assert.equal(t.requests[0].url, '/tickets/1/move');
    assert.equal(String(t.requests[0].init.body), 'status=done&first=1&async=1');
    await t.answer(0, {});
    assert.deepEqual(layout(t.body), {todo: '2:ann', doing: '3:ann', done: '1:ann'});
    assert.equal(t.card(1).inert, false);
    t.drag(2, 'done');
    await t.answer(1, {ok: false, text: async () => JSON.stringify({message: 'no'})});
    await t.answer(2, {text: async () => page({todo: [[2, 'ann']], doing: [[3, 'ann']], done: [[1, 'ann']]}, '2 open')});
    assert.deepEqual(layout(t.body), {todo: '2:ann', doing: '3:ann', done: '1:ann'}, 'a refused drag goes back');
    assert.deepEqual(t.navigations, []);
}
(async () => {
    await moves_one_card(); await assigns_in_place(); await leaves_a_filtered_view(); await refusals(); await drags();
    console.log('board: move, assign, filtered view, refusals and drags all leave the page in place');
})().catch(error => { console.error(error); process.exit(1); });
