/* node --test tests/      What can be checked about the page without a browser: its rules for safety and for reading. */
"use strict";
const test = require("node:test");
const assert = require("node:assert");
const fs = require("node:fs");
const path = require("node:path");

const read = (n) => fs.readFileSync(path.join(__dirname, "..", n), "utf8");
const html = read("index.html"), css = read("mods.css"), js = ["mods-core.js", "mods-adb.js", "mods-page.js"].map(read);

test("nothing from outside, nothing inline", () => {
    const csp = /http-equiv="Content-Security-Policy" content="([^"]+)"/.exec(html)[1];
    assert.match(csp, /default-src 'none'/);
    assert.match(csp, /script-src 'self';/);
    assert.match(csp, /style-src 'self';/);
    assert.match(csp, /connect-src 'self';/);
    assert.doesNotMatch(csp, /unsafe|\*|https?:/);
    assert.doesNotMatch(html, /\son[a-z]+=|\sstyle=|<style|<script>|javascript:/i);
    for (const m of html.matchAll(/(?:src|href)="([^"]*)"/g)) assert.ok(m[1].startsWith("data:image/svg+xml,") || fs.existsSync(path.join(__dirname, "..", m[1])), m[1]);
    assert.doesNotMatch(css, /@import|url\(/);
});

test("a mod's text can only become text", () => {
    for (const s of js) assert.doesNotMatch(s, /innerHTML|outerHTML|insertAdjacentHTML|document\.write|\beval\(|new Function|setTimeout\(\s*["'`]|createContextualFragment|srcdoc/);
});

test("a blocked mod is called blocked: withdrawn only means that it is no longer offered", () => {
    for (const s of js.concat(html)) assert.doesNotMatch(s.replace(/\/\*[^]*?\*\/|\/\/ .*/g, ""), /withdrawn/i);
});

test("every element the script asks for is on the page", () => {
    for (const m of js[2].matchAll(/\$\("([a-z-]+)"\)/g)) assert.ok(html.includes("id=\"" + m[1] + "\"") || js[2].includes("id: \"" + m[1] + "\""), m[1]);
});

test("text can be read on every surface", () => {
    const colour = (n) => new RegExp("--" + n + ": #([0-9a-f]{6})").exec(css)[1];
    const light = (hex) => {
        const [r, g, b] = [0, 2, 4].map((i) => parseInt(hex.substr(i, 2), 16) / 255).map((c) => (c <= 0.03928 ? c / 12.92 : ((c + 0.055) / 1.055) ** 2.4));
        return 0.2126 * r + 0.7152 * g + 0.0722 * b;
    };
    const contrast = (a, b) => { const [x, y] = [light(a), light(b)].sort((p, q) => q - p); return (x + 0.05) / (y + 0.05); };
    for (const text of ["text", "muted", "accent", "danger"]) for (const under of ["bg", "surface"])
        assert.ok(contrast(colour(text), colour(under)) >= 4.5, text + " on " + under);
    for (const under of ["accent", "danger", "text"]) assert.ok(contrast(colour("bg"), colour(under)) >= 4.5, "bg on " + under);
});

test("the repository's rules for files", () => {
    for (const s of [html, css, read("README.md"), ...js]) {
        assert.ok(!s.includes("\r"));
        assert.doesNotMatch(s, /[^\x00-\x7f]/);
        assert.doesNotMatch(s, /[a-z0-9._-]+@[a-z0-9-]+\.[a-z]{2,}/i);
    }
});
