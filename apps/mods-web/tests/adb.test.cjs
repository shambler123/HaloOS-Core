/* node --test tests/      The ADB client against a USB device made of JavaScript that behaves like adbd, and misbehaves. */
"use strict";
const test = require("node:test");
const assert = require("node:assert");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { spawnSync } = require("node:child_process");
const C = require("../mods-core.js");
const A = require("../mods-adb.js");
const CMD = A.CMD;

const FAST = { claim: 80, handshake: 80, open: 150, write: 300, idle: 300 };
const b = (s) => Uint8Array.from(Buffer.from(s, "latin1"));
const code = (want) => (e) => e instanceof A.AdbError && e.code === want || assert.fail("wanted " + want + ", got " + (e.code || e.stack));

/* options: split (bytes per USB piece), glue (packets of one answer in one piece), max (adbd's payload), stale (bytes left
 * over at the start), swallow (CNXNs it does not answer), auth, silent (never answers a stream), refuse, early (CLSE after
 * n packets of a push), full (sync FAIL after n bytes), claim ("never", "refuse"), noAdb, shell(command) -> text */
class FakeGoggles {
    constructor(options = {}) {
        this.o = { max: 256 * 1024, shell: () => "", ...options };
        this.vendorId = 0x2ca3; this.opened = false; this.closed = 0; this.log = []; this.files = new Map(); this.modes = new Map();
        this.queue = []; this.waiting = null; this.streams = new Map(); this.half = null; this.nextRemote = 100; this.cnxn = 0;
        const adb = { alternateSetting: 0, interfaceClass: 0xff, interfaceSubclass: 0x42, interfaceProtocol: 1,
            endpoints: [{ direction: "in", type: "bulk", endpointNumber: 3 }, { direction: "out", type: "bulk", endpointNumber: 4 }] };
        const camera = { alternateSetting: 0, interfaceClass: 0x0e, interfaceSubclass: 1, interfaceProtocol: 0, endpoints: [] };
        this.configuration = { interfaces: [{ interfaceNumber: 0, alternates: [camera] }].concat(this.o.noAdb ? [] : [{ interfaceNumber: 8, alternates: [adb] }]) };
        if (this.o.stale) this.queue.push(this.o.stale);
    }
    async open() { if (this.o.open === "refuse") throw new Error("Access denied."); this.opened = true; }
    async close() { this.opened = false; this.closed++; if (this.waiting) { const w = this.waiting; this.waiting = null; w.reject(new Error("The device was disconnected.")); } }
    claimInterface(n) {
        assert.strictEqual(n, 8);
        if (this.o.claim === "never") return new Promise((resolve) => { this.answerClaim = resolve; });
        return this.o.claim === "refuse" ? Promise.reject(new Error("Unable to claim interface.")) : Promise.resolve();
    }
    transferIn(ep, n) {
        assert.strictEqual(ep, 3);
        assert.strictEqual(n % 1024, 0);                                /* else real goggles answer with "babble" */
        assert.ok(!this.waiting);
        return new Promise((resolve, reject) => { this.waiting = { resolve, reject, n }; this.pump(); });
    }
    pump() {
        if (!this.waiting || !this.queue.length) return;
        const w = this.waiting, next = this.queue.shift();
        this.waiting = null;
        if (typeof next === "string") { w.resolve({ status: next }); return; }
        const n = Math.min(w.n, this.o.split || w.n);
        if (next.length > n) this.queue.unshift(next.subarray(n));
        const part = next.slice(0, n);
        setImmediate(() => w.resolve({ status: "ok", data: new DataView(part.buffer, 0, part.length) }));
    }
    async clearHalt() { this.log.push("clearHalt"); }
    async transferOut(ep, data) {
        assert.strictEqual(ep, 4);
        if (this.o.deaf) return new Promise(() => {});
        if (!this.opened) throw new Error("The device was disconnected.");
        if (!this.half) {
            assert.strictEqual(data.length, 24);
            const h = A.readHeader(data);
            assert.ok(h, "a header");
            if (h.length) { this.half = h; return { status: "ok", bytesWritten: 24 }; }
            this.packet(h, new Uint8Array(0));
        } else {
            const h = this.half;
            this.half = null;
            assert.strictEqual(data.length, h.length);
            this.packet(h, data.slice());
        }
        return { status: "ok", bytesWritten: data.length };
    }
    reply(...packets) {
        const parts = [];
        for (const [c, a0, a1, p = new Uint8Array(0)] of packets) { parts.push(A.header(c, a0, a1, p)); if (p.length) parts.push(p); }
        if (this.o.glue) this.queue.push(new Uint8Array(Buffer.concat(parts))); else this.queue.push(...parts);
        this.pump();
    }
    packet(h, p) {
        const text = C.latin1(p);
        this.log.push(Object.keys(CMD).find((k) => CMD[k] === h.command) + (h.command === CMD.OPEN ? " " + text.slice(0, -1) : ""));
        if (h.command === CMD.CNXN) {
            assert.strictEqual(text, "host::halo\0");
            if (this.cnxn++ < (this.o.swallow || 0)) return;
            if (this.o.auth) this.reply([CMD.AUTH, 1, 0, b("x".repeat(20))]);
            else this.reply([CMD.CNXN, 0x01000000, this.o.max, b("device::ro.product.name=e3t;\0")]);
            return;
        }
        if (h.command === CMD.OPEN) {
            if (this.o.silent) return;
            if (this.o.refuse) { this.reply([CMD.CLSE, 0, h.arg0]); return; }
            const s = { local: h.arg0, remote: this.nextRemote++, out: [], buf: new Uint8Array(0), sync: null, n: 0 };
            this.streams.set(s.remote, s);
            const service = text.slice(0, -1);
            if (service.startsWith("shell:")) {
                const out = b(this.o.shell(service.slice(6)) || "");
                for (let i = 0; i < out.length; i += this.o.max) s.out.push(out.slice(i, i + this.o.max));
                if (this.o.glue && s.out.length < 2) {
                    this.streams.delete(s.remote);
                    this.reply([CMD.OKAY, s.remote, s.local], ...s.out.map((x) => [CMD.WRTE, s.remote, s.local, x]), [CMD.CLSE, s.remote, s.local]);
                    return;
                }
                this.reply([CMD.OKAY, s.remote, s.local]);
                this.next(s);
            } else { s.sync = true; this.reply([CMD.OKAY, s.remote, s.local]); }
            return;
        }
        const s = this.streams.get(h.arg1);
        if (!s) return;
        assert.strictEqual(h.arg0, s.local);
        if (h.command === CMD.OKAY) { if (!s.sync) this.next(s); return; }
        if (h.command === CMD.CLSE) { this.streams.delete(s.remote); return; }
        assert.ok(p.length <= this.o.max);
        s.n++;
        if (this.o.early && s.n > this.o.early) { this.streams.delete(s.remote); this.reply([CMD.CLSE, s.remote, s.local]); return; }
        s.buf = new Uint8Array(Buffer.concat([s.buf, p]));
        this.reply([CMD.OKAY, s.remote, s.local]);
        this.syncData(s);
    }
    next(s) {
        if (s.out.length) { this.reply([CMD.WRTE, s.remote, s.local, s.out.shift()]); return; }
        if (this.o.hang) return;
        this.streams.delete(s.remote);
        this.reply([CMD.CLSE, s.remote, s.local]);
    }
    syncData(s) {
        for (;;) {
            if (s.buf.length < 8) return;
            const tag = C.latin1(s.buf.subarray(0, 4)), n = new DataView(s.buf.buffer, s.buf.byteOffset).getUint32(4, true);
            if (tag === "DONE") {
                if (s.failed) return;
                this.files.set(s.name, new Uint8Array(Buffer.concat(s.parts)));
                this.reply([CMD.WRTE, s.remote, s.local, C.asciiBytes("OKAY\0\0\0\0")]);
                s.buf = s.buf.slice(8);
                return;
            }
            assert.ok(tag === "SEND" || (tag === "DATA" && n <= 65536), tag);
            if (s.buf.length < 8 + n) return;
            const data = s.buf.slice(8, 8 + n);
            s.buf = s.buf.slice(8 + n);
            if (tag === "SEND") {
                const m = /^(.+),(\d+)$/.exec(C.latin1(data));
                s.name = m[1]; s.parts = []; s.size = 0;
                this.modes.set(s.name, Number(m[2]));
            } else {
                s.parts.push(data);
                s.size += n;
                if (this.o.full && s.size > this.o.full && !s.failed) {
                    s.failed = true;
                    const why = b("No space left on device");
                    this.reply([CMD.WRTE, s.remote, s.local, new Uint8Array(Buffer.concat([Buffer.from("FAIL"), Buffer.from([why.length, 0, 0, 0]), why]))]);
                }
            }
        }
    }
}
const connect = async (o) => { const d = new FakeGoggles(o); return [d, await A.openGoggles(d, FAST)]; };

test("a command and its answer", async () => {
    const [d, c] = await connect({ shell: (l) => "you said " + l + "\n" });
    assert.strictEqual(c.maxPayload, 256 * 1024);
    assert.strictEqual(await c.shell("echo hi"), "you said echo hi\n");
    assert.strictEqual(await c.shell("x"), "you said x\n");
    assert.strictEqual(c.streams.size, 0);
    c.close();
    assert.ok(d.closed);
    await assert.rejects(c.shell("x"), code("gone"));
});

test("packets in pieces of 1, 7, 24 and 1000 bytes, and several in one piece", async () => {
    const long = Array.from({ length: 9000 }, (_, i) => "line " + i).join("\n") + "\n";
    for (const o of [{ split: 1, max: 4096, shell: () => long.slice(0, 9000) }, { split: 7, shell: () => long.slice(0, 40000) }, { split: 24, shell: () => long },
        { split: 1000, shell: () => long }, { glue: true, shell: () => long }, { glue: true, split: 13, shell: () => long.slice(0, 40000) }, { max: 4096, shell: () => long }]) {
        const [, c] = await connect(o);
        const want = o.shell(), got = await c.shell("x", { idle: 5000 });
        assert.ok(got === want, JSON.stringify({ split: o.split, glue: o.glue, got: got.length, want: want.length }));
        c.close();
    }
});

test("only the end of an endless answer is kept", async () => {
    const [, c] = await connect({ max: 4096, shell: () => "x".repeat(300000) + "\nok\n" });
    const got = await c.shell("x", { limit: 20000 });
    assert.ok(got.length >= 20000 && got.length < 20000 + 4096 + 1);
    assert.strictEqual(C.parseResult(got).ok, true);
    c.close();
});

test("left-over bytes and a swallowed first packet do not stop the handshake", async () => {
    for (const o of [{ stale: b("rest of an old packet") }, { stale: b("z".repeat(5000)) }, { stale: A.header(CMD.CLSE, 5, 1, new Uint8Array(0)) }, { stale: A.header(CMD.WRTE, 5, 1, new Uint8Array(200000)) }, { swallow: 1 }]) {
        const [d, c] = await connect({ ...o, shell: () => "ok\n" });
        assert.strictEqual(await c.shell("x"), "ok\n");
        assert.strictEqual(d.cnxn, o.swallow ? 2 : 1);
        c.close();
    }
});

test("goggles that say nothing", async () => {
    const d = new FakeGoggles({ swallow: 99 });
    await assert.rejects(A.openGoggles(d, FAST), code("silent"));
    assert.ok(d.closed);
    const deaf = new FakeGoggles({ deaf: true });
    await assert.rejects(A.openGoggles(deaf, FAST), code("silent"));
    assert.ok(deaf.closed);
    const [, c] = await connect({ silent: true });
    await assert.rejects(c.shell("x"), code("silent"));
    assert.strictEqual(c.streams.size, 0);
    c.close();
    const [, h] = await connect({ hang: true, shell: () => "half an ans" });
    await assert.rejects(h.shell("x"), code("silent"));
    h.close();
});

test("goggles that ask for a key, have no ADB, refuse a stream", async () => {
    await assert.rejects(A.openGoggles(new FakeGoggles({ auth: true }), FAST), code("key"));
    await assert.rejects(A.openGoggles(new FakeGoggles({ noAdb: true }), FAST), code("key"));
    const [, c] = await connect({ refuse: true });
    await assert.rejects(c.shell("x"), code("refused"));
    c.close();
});

test("another program has the goggles", async () => {
    for (const o of [{ open: "refuse" }, { claim: "refuse" }]) {
        const d = new FakeGoggles(o);
        await assert.rejects(A.openGoggles(d, FAST), code("busy"));
        assert.ok(d.closed);
    }
});

test("Windows without a driver: the claim never answers, then answers late", async () => {
    const d = new FakeGoggles({ claim: "never" }), t = Date.now();
    await assert.rejects(A.openGoggles(d, FAST), code("driver"));
    assert.ok(Date.now() - t < 1000);
    await assert.rejects(A.openGoggles(new FakeGoggles(), FAST), code("driver"));   /* the first claim is still open */
    d.answerClaim();
    await new Promise((r) => setTimeout(r, 10));
    assert.ok(d.closed);                                                              /* the interface was given back */
    const [, c] = await connect({ shell: () => "ok\n" });
    assert.strictEqual(await c.shell("x"), "ok\n");
    c.close();
});

test("a stall is cleared, a broken read ends every wait", async () => {
    const [d, c] = await connect({ shell: () => "ok\n" });
    let why = null;
    c.onclose = (e) => { why = e; };
    d.queue.push("stall");
    d.pump();
    assert.strictEqual(await c.shell("x"), "ok\n");
    assert.ok(d.log.includes("clearHalt"));
    d.o.shell = () => "";
    d.o.hang = true;
    const waiting = c.shell("x");
    setTimeout(() => { d.queue.push("babble"); d.pump(); }, 20);
    await assert.rejects(waiting, code("gone"));
    assert.strictEqual(why.code, "gone");
});

test("a packet that is not one, after the handshake, ends the connection", async () => {
    const [d, c] = await connect({ hang: true });
    const waiting = c.shell("x");
    setTimeout(() => { d.queue.push(b("this is certainly not a header at all")); d.pump(); }, 10);
    await assert.rejects(waiting, code("failed"));
    assert.ok(c.closed);
});

test("a push of 6 MiB arrives whole, whatever adbd's packet size", async () => {
    const data = new Uint8Array(6 * 1024 * 1024);
    for (let i = 0; i < data.length; i++) data[i] = (i * 31 + (i >> 8)) & 255;
    for (const o of [{}, { max: 4096 }, { split: 11 }]) {
        const [d, c] = await connect(o);
        let last = 0;
        await c.push("/blackbox/halo/mods/x", data, 0o644, (n) => { assert.ok(n > last); last = n; });
        assert.strictEqual(last, data.length);
        assert.ok(Buffer.from(d.files.get("/blackbox/halo/mods/x")).equals(Buffer.from(data)));
        assert.strictEqual(d.modes.get("/blackbox/halo/mods/x"), 0o100644);
        c.close();
    }
});

test("an empty file, and sizes around a packet", async () => {
    const [d, c] = await connect({});
    for (const n of [0, 1, 16375, 16376, 16377, 32752]) {
        await c.push("/x" + n, new Uint8Array(n).fill(7), 0o755);
        assert.strictEqual(d.files.get("/x" + n).length, n);
    }
    c.close();
});

test("a push the goggles end or refuse is an error, never a success", async () => {
    let [d, c] = await connect({ early: 3 });
    await assert.rejects(c.push("/x", new Uint8Array(200000), 0o644), code("cut"));
    assert.strictEqual(d.files.size, 0);
    c.close();
    [d, c] = await connect({ full: 50000 });
    await assert.rejects(c.push("/x", new Uint8Array(200000), 0o644), (e) => e.code === "failed" && /No space left/.test(e.message));
    assert.strictEqual(d.files.size, 0);
    assert.strictEqual(await c.shell("x"), "");                                       /* the connection is still good */
    c.close();
});

test("unplugged in the middle of a push", async () => {
    const [d, c] = await connect({});
    const waiting = c.push("/x", new Uint8Array(4 * 1024 * 1024), 0o644, (n) => { if (n > 100000) d.close(); });
    await assert.rejects(waiting, code("gone"));
    assert.ok(c.closed);
});

// ---- the backend

const PKG = new Map([["mod.conf", b("halomod=1\nid=abc\nname=Abc\nversion=1.0.0\nauthor=Me\nlicence=MIT\nrun=bin/main.sh\nswitch=s|S|on\npanel=text\n")],
    ["bin/main.sh", b("#!/system/bin/sh\necho hi\n")]]);

async function backend(options, site) {
    const d = new FakeGoggles(options);
    const usb = { getDevices: async () => [], requestDevice: async (o) => { assert.strictEqual(o.filters[0].vendorId, 0x2ca3); return d; }, addEventListener() {} };
    const back = new A.UsbBackend(usb, site || { index: async () => { throw new Error("no catalogue"); } }, FAST);
    await back.connect();
    return [d, back];
}

test("the backend: errors of the goggles come through, an upload is cleaned up", async () => {
    let commit = "err not enough space\n", df = "/dev/x 100 100 9000000 1% /blackbox\nok\n";
    const lines = [];
    const [d, back] = await backend({ shell: (l) => { lines.push(l); return /mkdir/.test(l) ? df : / commit /.test(l) ? commit : /enable/.test(l) ? "err blocked: crashes\n" : ""; } });
    const pkg = await C.readPackage(C.makeZip(PKG));
    assert.deepStrictEqual(await back.cmd({ cmd: "enable", id: "abc" }), { ok: false, reason: "blocked: crashes" });
    assert.deepStrictEqual(await back.cmd({ cmd: "disable", id: "abc" }), { ok: false, reason: "no answer" });
    await assert.rejects(back.cmd({ cmd: "enable", id: "$(reboot)" }), C.ModError);
    assert.deepStrictEqual(await back.install(pkg, {}), { ok: false, reason: "not enough space" });
    assert.match(lines.at(-1), /^rm -rf \/blackbox\/halo\/mods\/\.staging\/abc\.[0-9a-f]{8}$/);
    assert.strictEqual(d.files.size, 3);
    commit = "";                                                                     /* no answer: the goggles may still be at it */
    assert.deepStrictEqual(await back.install(pkg, {}), { ok: false, reason: "no answer" });
    assert.match(lines.at(-1), / commit /);
    commit = "ok\n";
    assert.deepStrictEqual(await back.install(pkg, { replace: true }), { ok: true, reason: "" });
    assert.match(lines.at(-1), new RegExp("^sh /blackbox/halo/halo_mods.sh commit abc\\.[0-9a-f]{8} file " + pkg.files_sha256 + " replace </dev/null 2>/dev/null$"));
    const run = [...d.modes].filter(([n]) => n.endsWith("/bin/main.sh"));
    assert.ok(run.length === 3 && run.every(([, m]) => m === 0o100755));
    df = "/dev/x 100 100 50000 1% /blackbox\nok\n";
    const before = d.files.size;
    assert.match((await back.install(pkg, {})).reason, /free space/);
    assert.strictEqual(d.files.size, before);
    d.o.early = 1;
    df = "/dev/x 100 100 9000000 1% /blackbox\nok\n";
    await assert.rejects(back.install(pkg, {}), code("cut"));
    assert.match(lines.at(-1), /^rm -rf /);
    let gone = null;
    back.onchange = (e) => { gone = e; };
    d.close();
    await new Promise((r) => setTimeout(r, 10));
    assert.strictEqual(gone.code, "gone");
    assert.strictEqual((await back.state()).connected, false);
});

/* The real command lines in a real shell, with a small stand-in for halo_mods.sh. Needs sh, od and head. */
const SH = ["dash", "sh"].find((s) => spawnSync(s, ["-c", "echo a | od -An -v -tx1 | head -c 4"]).status === 0);

test("the state line and an install in a real shell", { skip: !SH && "no sh here" }, async (t) => {
    const root = fs.mkdtempSync(path.join(os.tmpdir(), "halo-mods-web-"));
    t.after(() => fs.rmSync(root, { recursive: true, force: true }));
    const halo = path.join(root, "halo").replace(/\\/g, "/"), blocks = [];
    fs.mkdirSync(halo + "/mods/abc", { recursive: true });
    fs.mkdirSync(halo + "/mods/.state/abc", { recursive: true });
    const shell = (l) => {
        const r = spawnSync(SH, ["-c", l.replaceAll("/blackbox/halo", halo).replaceAll("/tmp/halo_mods.held", halo + "/held")], { encoding: "latin1" });
        return r.stdout + r.stderr;
    };
    const site = { index: async () => ({ serial: 5, mods: [], blocked: [{ id: "bad", version: "all", reason: "crashes" }] }) };
    const [d, back] = await backend({ shell: (l) => {
        for (const [name, data] of d.files) {
            const to = name.replace("/blackbox/halo", halo);
            if (name.endsWith(".blocked.new")) blocks.push(C.latin1(data));
            fs.writeFileSync(to, data);
        }
        d.files.clear();
        return shell(l);
    } }, site);
    assert.strictEqual((await back.state()).error, "no mods");
    fs.writeFileSync(halo + "/mods/abc/mod.conf", PKG.get("mod.conf"));
    fs.writeFileSync(halo + "/mods/.state/abc/settings", "s=off\npanel=5\n");
    fs.writeFileSync(halo + "/mods/.blocked", "serial=4\n");
    fs.writeFileSync(halo + "/halo_mods.sh", "case $1 in\napi) echo 'halo_mods 1 0.9.193 g2';;\nlist) printf 'abc\\t1.0.0\\t1\\t1\\t-\\tfile\\t-\\tAbc\\n';;\n" +
        "commit) cd " + halo + "/mods/.staging/$2 && sha256sum mod.conf bin/main.sh | sed 's/ \\*/  /' | sort -k 2 | cmp - .files || { echo 'err files'; exit; };;\nblock) ;;\n*) echo 'err what'; exit;;\nesac\necho ok\n");
    const s = await back.state();
    assert.strictEqual(s.error, "");
    assert.deepStrictEqual([s.version, s.model, s.paused, s.serial, s.mods.length], ["0.9.193", "g2", "", 4, 1]);
    assert.deepStrictEqual(s.mods[0].settings, { s: "off", panel: "5" });
    assert.deepStrictEqual(C.fromBase64(s.mods[0].conf), PKG.get("mod.conf"));
    assert.deepStrictEqual(blocks, ["serial=5\nbad all crashes\n"]);
    await back.state();
    assert.strictEqual(blocks.length, 1);                                             /* once per connection */
    const pkg = await C.readPackage(C.makeZip(PKG));
    assert.deepStrictEqual(await back.install(pkg, {}), { ok: true, reason: "" });
    fs.writeFileSync(halo + "/mods/.off", "safe\n");
    assert.strictEqual((await back.state()).paused, "safe");
    fs.writeFileSync(halo + "/mods/.off", "");
    fs.rmSync(halo + "/mods/.off");
    fs.writeFileSync(halo + "/held", "");
    assert.strictEqual((await back.state()).paused, "held");
    back.disconnect();
});

test("an older catalogue than the goggles know is not sent and not trusted", async () => {
    const pkg = await C.readPackage(C.makeZip(PKG)), lines = [];
    const entry = { id: "abc", version: "1.0.0", sha256: pkg.sha256, files_sha256: pkg.files_sha256 };
    const site = { index: async () => ({ serial: 5, mods: [entry], blocked: [] }) };
    let serial = 6;
    const run = async () => {
        const [d, back] = await backend({ shell: (l) => {
            lines.push(l);
            return l.includes("@none") ? "@api\nhalo_mods 1 0.9.193 g2\nok\n@list\nok\n@off\n@held\n@serial\n" + Buffer.from("serial=" + serial + "\n").toString("hex") + "\n@end\n" : /mkdir/.test(l) ? "ok\n" : "ok\n";
        } }, site);
        await back.state();
        await back.install(pkg, {});
        back.disconnect();
        return d;
    };
    const d = await run();
    assert.ok(![...d.files.keys()].some((n) => n.endsWith(".blocked.new")));
    assert.match(lines.at(-1), / file [0-9a-f]{64} </);
    serial = 5;
    assert.ok([...(await run()).files.keys()].some((n) => n.endsWith(".blocked.new")));
    assert.match(lines.at(-1), / catalogue [0-9a-f]{64} </);
});
