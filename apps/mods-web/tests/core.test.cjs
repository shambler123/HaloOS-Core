/* node --test tests/      The rules of docs/MODS.md: the shared cases, hostile archives, looks, the catalogue. */
"use strict";
const test = require("node:test");
const assert = require("node:assert");
const fs = require("node:fs");
const path = require("node:path");
const zlib = require("node:zlib");
const C = require("../mods-core.js");

const VECTORS = JSON.parse(fs.readFileSync(path.join(__dirname, "../../../plugins/halo_os/tests/mods/vectors.json"), "utf8"));
const bytes = (s) => Uint8Array.from(Buffer.from(s, "latin1"));
const HEAD = "halomod=1\nid=abc\nname=Abc\nversion=1.0.0\nauthor=Me\nlicence=MIT\n";
const PROG = HEAD + "run=main.sh\n";
const refuse = (fn, words) => assert.throws(fn, (e) => e instanceof C.ModError && (!words || words.test(e.message)) || assert.fail(String(e)));
const refuseLater = (p, words) => assert.rejects(p, (e) => e instanceof C.ModError && (!words || words.test(e.message)) || assert.fail(String(e)));

// ---- the shared cases

test("mod.conf: every shared case", () => {
    const wrong = [];
    for (const c of VECTORS.conf) {
        let got;
        try { got = C.dumpConf(C.parseConf(C.fromBase64(c.b64))); }
        catch (e) { if (!(e instanceof C.ModError)) throw e; got = null; }
        if (got !== (c.reject ? null : c.dump)) wrong.push(c.name + ": " + JSON.stringify(got));
    }
    assert.deepStrictEqual(wrong, []);
    assert.ok(VECTORS.conf.length > 100);
});

test("names only the catalogue may use: every shared case", () => {
    for (const c of VECTORS.reserved) assert.strictEqual(C.reservedProblem(C.parseConf(C.fromBase64(c.b64))) === "", c.allowed, c.name);
});

test("file names: every shared case", () => {
    for (const c of VECTORS.paths) {
        let ok = true;
        try { C.checkNames(c.names); } catch (e) { if (!(e instanceof C.ModError)) throw e; ok = false; }
        assert.strictEqual(ok, c.ok, c.name);
    }
});

test("versions: every shared case, both ways round", () => {
    for (const c of VECTORS.versions) {
        assert.strictEqual(C.compareVersions(c.a, c.b), c.cmp);
        assert.strictEqual(C.compareVersions(c.b, c.a), c.cmp === 0 ? 0 : -c.cmp);
    }
});

test("files_sha256: every shared case", async () => {
    for (const c of VECTORS.listings) {
        const files = new Map(Object.entries(c.files).map(([n, b]) => [n, C.fromBase64(b)]));
        const list = await C.listing(files);
        assert.strictEqual(list, c.listing);
        assert.strictEqual(await C.sha256(C.asciiBytes(list)), c.files_sha256);
    }
});

// ---- packages

/* A ZIP writer that can lie. Each entry: {name, data, method, and any field to override in either header}. */
function zip(entries, opt = {}) {
    const chunks = [Buffer.from(opt.before || "")], dir = [];
    let at = chunks[0].length;
    for (const e of entries) {
        const data = Buffer.from(e.data || ""), method = e.method || 0;
        const packed = e.packed || (method === 8 ? zlib.deflateRawSync(data) : data);
        const crc = e.crc === undefined ? zlib.crc32(data) : e.crc, size = e.size === undefined ? data.length : e.size;
        const name = Buffer.from(e.name, "latin1"), local = Buffer.from(e.local === undefined ? e.name : e.local, "latin1");
        const extra = Buffer.from(e.extra || ""), lx = Buffer.from(e.localExtra || "");
        const h = Buffer.alloc(30), c = Buffer.alloc(46);
        h.writeUInt32LE(0x04034b50, 0); h.writeUInt16LE(20, 4); h.writeUInt16LE(e.localFlags ?? e.flags ?? 0, 6);
        h.writeUInt16LE(e.localMethod ?? method, 8); h.writeUInt32LE(e.localCrc ?? crc, 14);
        h.writeUInt32LE(e.localPacked ?? packed.length, 18); h.writeUInt32LE(e.localSize ?? size, 22);
        h.writeUInt16LE(local.length, 26); h.writeUInt16LE(lx.length, 28);
        c.writeUInt32LE(0x02014b50, 0); c.writeUInt16LE(e.madeBy ?? 0x0314, 4); c.writeUInt16LE(20, 6); c.writeUInt16LE(e.flags || 0, 8);
        c.writeUInt16LE(method, 10); c.writeUInt32LE(crc, 16); c.writeUInt32LE(e.dirPacked ?? packed.length, 20); c.writeUInt32LE(size, 24);
        c.writeUInt16LE(name.length, 28); c.writeUInt16LE(extra.length, 30); c.writeUInt16LE(e.disk || 0, 34);
        c.writeUInt32LE((((e.mode ?? 0o100644) << 16) | (e.dos || 0)) >>> 0, 38); c.writeUInt32LE(e.at ?? at, 42);
        dir.push(c, name, extra);
        const gap = Buffer.from(e.after || "");
        chunks.push(h, local, lx, packed, gap);
        at += 30 + local.length + lx.length + packed.length + gap.length;
    }
    const cd = Buffer.concat(dir), end = Buffer.alloc(22), comment = Buffer.from(opt.comment || "");
    end.writeUInt32LE(0x06054b50, 0); end.writeUInt16LE(opt.disk || 0, 4); end.writeUInt16LE(opt.count ?? entries.length, 8);
    end.writeUInt16LE(opt.total ?? opt.count ?? entries.length, 10); end.writeUInt32LE(opt.dirSize ?? cd.length, 12);
    end.writeUInt32LE(opt.dirAt ?? at, 16); end.writeUInt16LE(comment.length, 20);
    return new Uint8Array(Buffer.concat([...chunks, cd, Buffer.from(opt.beforeEnd || ""), end, comment, Buffer.from(opt.after || "")]));
}
const CONF = { name: "mod.conf", data: PROG }, MAIN = { name: "main.sh", data: "echo hi\n" };

test("a plain package, stored and packed, reads the same", async () => {
    const a = await C.readPackage(zip([CONF, MAIN]));
    const b = await C.readPackage(zip([{ ...MAIN, method: 8 }, { ...CONF, method: 8, flags: 0x0802 }, { name: "bin/", mode: 0o40755, dos: 0x10 }]));
    assert.strictEqual(a.conf.id, "abc");
    assert.strictEqual(a.kind, "program");
    assert.strictEqual(a.files_sha256, b.files_sha256);
    assert.notStrictEqual(a.sha256, b.sha256);
    assert.deepStrictEqual([...b.files.keys()].sort(), ["main.sh", "mod.conf"]);
    assert.strictEqual(a.sha256, require("node:crypto").createHash("sha256").update(zip([CONF, MAIN])).digest("hex"));
});

test("makeZip: what it writes reads back, and is the same every time", async () => {
    const files = new Map([["mod.conf", bytes(PROG)], ["main.sh", bytes("echo hi\n")], ["b/x", new Uint8Array(0)]]);
    const one = C.makeZip(files), two = C.makeZip(new Map([...files].reverse()));
    assert.deepStrictEqual(one, two);
    const back = await C.unzip(one);
    assert.deepStrictEqual([...back.keys()], ["b/x", "main.sh", "mod.conf"]);
    assert.deepStrictEqual(back.get("main.sh"), files.get("main.sh"));
});

const HOSTILE = {
    "nothing": new Uint8Array(0),
    "not a zip": bytes("hello, this is not an archive at all"),
    "cut off": zip([CONF, MAIN]).slice(0, -5),
    "an archive comment": zip([CONF, MAIN], { comment: "hi" }),
    "bytes behind the end": zip([CONF, MAIN], { after: "xx" }),
    "bytes before the first header": zip([CONF, MAIN], { before: "MZ" }),
    "bytes before the first header, offsets not moved": Uint8Array.from([1, 2, ...zip([CONF, MAIN])]),
    "a gap between two files": zip([{ ...CONF, after: "hidden" }, MAIN]),
    "a gap before the list": zip([CONF, { ...MAIN, after: "hidden" }]),
    "something between list and end": zip([CONF, MAIN], { beforeEnd: "hidden" }),
    "two entries for one place": zip([CONF, { ...MAIN, at: 0 }]),
    "a wrong count": zip([CONF, MAIN], { count: 1 }),
    "two counts": zip([CONF, MAIN], { count: 2, total: 1 }),
    "a list outside the file": zip([CONF, MAIN], { dirAt: 0x7fffffff }),
    "ZIP64 marks": zip([CONF, MAIN], { count: 0xffff, dirSize: 0xffffffff, dirAt: 0xffffffff }),
    "a ZIP64 extra": zip([CONF, { ...MAIN, extra: Buffer.from([1, 0, 0, 0]) }]),
    "a second name in an extra": zip([CONF, { ...MAIN, localExtra: Buffer.from([0x75, 0x70, 1, 0, 1]) }]),
    "a broken extra": zip([CONF, { ...MAIN, extra: Buffer.from([9, 9, 200, 0]) }]),
    "a second disk": zip([CONF, MAIN], { disk: 1 }),
    "an entry on another disk": zip([CONF, { ...MAIN, disk: 1 }]),
    "encrypted": zip([CONF, { ...MAIN, flags: 1 }]),
    "strong encryption": zip([CONF, { ...MAIN, flags: 0x41 }]),
    "sizes behind the data": zip([CONF, { ...MAIN, flags: 8 }]),
    "method 12": zip([CONF, { ...MAIN, method: 12 }]),
    "another method in the local header": zip([CONF, { ...MAIN, localMethod: 8 }]),
    "another name in the local header": zip([CONF, { ...MAIN, local: "evil.sh" }]),
    "a longer name in the local header": zip([CONF, { ...MAIN, local: "main.sh2" }]),
    "another size in the local header": zip([CONF, { ...MAIN, localSize: 3 }]),
    "another CRC in the local header": zip([CONF, { ...MAIN, localCrc: 3 }]),
    "a wrong CRC": zip([CONF, { ...MAIN, crc: 3 }]),
    "a wrong CRC, packed": zip([CONF, { ...MAIN, crc: 3, method: 8 }]),
    "stored with two sizes": zip([CONF, { ...MAIN, size: 4 }]),
    "more than declared": zip([CONF, { name: "main.sh", data: "x".repeat(5000), method: 8, size: 10 }]),
    "less than declared": zip([CONF, { ...MAIN, method: 8, size: 5000 }]),
    "junk behind the packed data": zip([CONF, { ...MAIN, method: 8, packed: Buffer.concat([zlib.deflateRawSync("echo hi\n"), Buffer.from("zz")]) }]),
    "packed data cut off": zip([CONF, { ...MAIN, method: 8, packed: zlib.deflateRawSync("echo hi\n").subarray(0, 4) }]),
    "a link": zip([CONF, { ...MAIN, mode: 0o120777 }]),
    "a device": zip([CONF, { ...MAIN, mode: 0o020666 }]),
    "a folder that says it is a file": zip([CONF, MAIN, { name: "bin/", mode: 0o100644 }]),
    "a file that says it is a folder": zip([CONF, { ...MAIN, mode: 0o040755 }]),
    "a file with the DOS folder mark": zip([CONF, { ...MAIN, dos: 0x10, mode: 0 }]),
    "a folder with content": zip([CONF, MAIN, { name: "bin/", mode: 0o40755, data: "hi" }]),
    "a NUL in a name": zip([CONF, { ...MAIN, name: "main.sh\0.txt" }]),
    "a backslash": zip([CONF, MAIN, { name: "a\\b" }]),
    "up": zip([CONF, MAIN, { name: "../../halo_os.so" }]),
    "twice": zip([CONF, MAIN, MAIN]),
    "twice by case": zip([CONF, MAIN, { name: "MAIN.sh" }]),
    "mod.conf only in a folder": zip([{ ...CONF, name: "x/mod.conf" }, MAIN]),
    "MOD.CONF in capitals": zip([{ ...CONF, name: "MOD.CONF" }, MAIN]),
    "201 files": zip([CONF, MAIN, ...Array.from({ length: 199 }, (_, i) => ({ name: "f" + i }))]),
    "32 MiB and one byte": zip([CONF, { ...MAIN, data: Buffer.alloc(32 * 1024 * 1024 + 1 - PROG.length), method: 8 }]),
    "packed larger than 16 MiB": zip([CONF, { ...MAIN, data: Buffer.alloc(16 * 1024 * 1024) }])
};

for (const [name, data] of Object.entries(HOSTILE))
    test("refused: " + name, () => refuseLater(C.readPackage(data)));

test("200 files and exactly 32 MiB are fine", async () => {
    assert.strictEqual((await C.unzip(zip([CONF, MAIN, ...Array.from({ length: 198 }, (_, i) => ({ name: "f" + i }))]))).size, 200);
    const big = await C.unzip(zip([CONF, { ...MAIN, data: Buffer.alloc(32 * 1024 * 1024 - PROG.length), method: 8 }]));
    assert.strictEqual(big.get("main.sh").length, 32 * 1024 * 1024 - PROG.length);
});

test("a bomb stops at the size it declares", async () => {
    const packed = zlib.deflateRawSync(Buffer.alloc(512 * 1024 * 1024), { level: 1 });
    assert.ok(packed.length < 16 * 1024 * 1024);
    const before = process.memoryUsage().arrayBuffers, t = Date.now();
    await refuseLater(C.readPackage(zip([CONF, { name: "main.sh", data: "", packed, method: 8, size: 1000, crc: 0 }])), /larger than the package says/);
    assert.ok(process.memoryUsage().arrayBuffers - before < 64 * 1024 * 1024);
    assert.ok(Date.now() - t < 3000);
});

test("random damage never gets past the reader as something else", async () => {
    const good = zip([CONF, { ...MAIN, method: 8 }]), want = await C.readPackage(good);
    let seed = 1;
    const rnd = (n) => (seed = (seed * 1103515245 + 12345) & 0x7fffffff) % n;
    for (let i = 0; i < 1500; i++) {
        const bad = good.slice();
        bad[rnd(bad.length)] ^= 1 << rnd(8);
        try { assert.strictEqual((await C.readPackage(bad)).files_sha256, want.files_sha256); }
        catch (e) { if (!(e instanceof C.ModError)) throw e; }
    }
});

// ---- what is in the files

function png(w, h, o = {}) {
    const chunk = (type, data) => {
        const body = Buffer.concat([Buffer.from(type), data]), c = Buffer.alloc(12 + data.length);
        c.writeUInt32BE(data.length, 0); body.copy(c, 4); c.writeUInt32BE(zlib.crc32(body), 8 + data.length);
        return c;
    };
    const colour = o.colour ?? 6, head = Buffer.alloc(13), channels = { 0: 1, 2: 3, 3: 1, 4: 2, 6: 4 }[colour];
    head.writeUInt32BE(w, 0); head.writeUInt32BE(h, 4);
    head[8] = o.depth || 8; head[9] = colour; head[12] = o.interlace || 0;
    const parts = [Buffer.from([0x89, 0x50, 0x4e, 0x47, 13, 10, 26, 10]), chunk("IHDR", head)];
    if (colour === 3 && !o.noPalette) parts.push(chunk("PLTE", Buffer.alloc(6)));
    parts.push(chunk("IDAT", Buffer.concat([zlib.deflateSync(Buffer.alloc((w * channels + 1) * h + (o.more || 0), o.fill || 0), { level: 1 }), Buffer.from(o.tail || "")])));
    if (o.chunk) parts.push(chunk("IDAT", Buffer.from(o.chunk)));
    if (!o.noEnd) parts.push(chunk("IEND", Buffer.alloc(0)));
    const out = Buffer.concat(parts);
    if (o.flip) out[out.length - 20] ^= 1;
    return out;
}
function jpg(w, h, sof = 0xc0, o = {}) {
    const s = Buffer.from([0xff, sof, 0, 17, 8, h >> 8, h & 255, w >> 8, w & 255, o.parts || 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1]);
    return Buffer.concat([Buffer.from([0xff, 0xd8, 0xff, 0xe0, 0, 4, 1, 2]), s, Buffer.from([0xff, 0xda, 0, 2, 1, 2, 3]), Buffer.from(o.cut ? [] : [0xff, 0xd9])]);
}
function wav(samples, o = {}) {
    const b = Buffer.alloc(44 + samples * 4);
    b.write("RIFF", 0); b.writeUInt32LE(b.length - 8, 4); b.write("WAVEfmt ", 8); b.writeUInt32LE(16, 16); b.writeUInt16LE(1, 20);
    b.writeUInt16LE(o.channels || 2, 22); b.writeUInt32LE(o.rate || 48000, 24); b.writeUInt32LE(192000, 28); b.writeUInt16LE(4, 32);
    b.writeUInt16LE(16, 34); b.write("data", 36); b.writeUInt32LE((o.data ?? samples * 4), 40);
    return b;
}
const look = (line, files) => C.readPackage(zip([{ name: "mod.conf", data: HEAD + line + "\n" }, ...Object.entries(files).map(([name, data]) => ({ name, data }))]));

test("looks that are fine", async () => {
    const p = await look("theme=t.halotheme\nwallpaper=w.jpg\nboot_sound=s.wav\nfont_inav=f\nfont_bf=g/bf", {
        "t.halotheme": "accent=FF0000\nfg = #00ff00\n", "w.jpg": jpg(1920, 1080), "s.wav": wav(48000 * 6), "f/font_36x54.png": png(72, 13824),
        "g/bf/font_24x36.png": png(24, 9216, { colour: 3 }), "LICENSE.txt": "x", "f/README.md": "x", "NOTICE": ""
    });
    assert.strictEqual(p.kind, "look");
    assert.strictEqual(p.contents.length, 5);
});

test("the picture on the button, of a look and of a program", async () => {
    const p = await look("theme=t.halotheme\nart=art.png", { "t.halotheme": "accent=FF0000\n", "art.png": png(480, 112) });
    assert.strictEqual(p.conf.art, "art.png");
    const prog = (art) => C.readPackage(zip([{ name: "mod.conf", data: HEAD + "run=x.sh\nart=a/b.png\n" }, { name: "x.sh", data: "echo\n" }].concat(art ? [{ name: "a/b.png", data: art }] : [])));
    await prog(png(480, 112));
    await refuseLater(prog(null), /not in the package/);
    await refuseLater(prog(png(480, 113)), /480x112/);
    await refuseLater(prog(Buffer.concat([png(480, 112), Buffer.alloc(256 * 1024)])), /256 KiB/);
    refuse(() => C.parseConf(bytes(HEAD + "run=x.sh\nart=a.jpg\n")), /\.png/);
});

const BAD_LOOKS = {
    "a file that is not there": ["theme=t.halotheme", {}],
    "a theme without a colour": ["theme=t.halotheme", { "t.halotheme": "accent=red\n" }],
    "a theme of 1024 bytes": ["theme=t.halotheme", { "t.halotheme": "accent=FF0000\n" + "#".repeat(1010) }],
    "another file in a look": ["theme=t.halotheme", { "t.halotheme": "accent=FF0000\n", "run.sh": "reboot" }],
    "a small wallpaper": ["wallpaper=w.jpg", { "w.jpg": jpg(1280, 720) }],
    "a huge wallpaper": ["wallpaper=w.jpg", { "w.jpg": jpg(20000, 20000) }],
    "a progressive wallpaper": ["wallpaper=w.jpg", { "w.jpg": jpg(1920, 1080, 0xc2) }],
    "a PNG called .jpg": ["wallpaper=w.jpg", { "w.jpg": png(1920, 1080) }],
    "a PNG wallpaper": ["wallpaper=w.png", { "w.png": png(1920, 1080, { colour: 2 }) }],
    "a JPEG as a font": ["font_bf=f", { "f/font_36x54.png": jpg(36, 13824) }],
    "a PNG with bytes behind the picture data": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { colour: 0, tail: "xx" }) }],
    "a PNG with a byte in another chunk behind the picture data": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { colour: 0, chunk: "x" }) }],
    "a 16 bit PNG": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { depth: 16 }) }],
    "an interlaced PNG": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { interlace: 1 }) }],
    "a PNG with a wrong checksum": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { flip: 1 }) }],
    "a PNG without an end": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { noEnd: 1 }) }],
    "a PNG with more picture than it says": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { more: 1 }) }],
    "a PNG with less picture than it says": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { more: -1 }) }],
    "a PNG with an unknown row filter": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { fill: 9 }) }],
    "a palette PNG without a palette": ["font_bf=f", { "f/font_36x54.png": png(36, 13824, { colour: 3, noPalette: 1 }) }],
    "a JPEG in CMYK": ["wallpaper=w.jpg", { "w.jpg": jpg(1920, 1080, 0xc0, { parts: 4 }) }],
    "a JPEG that is cut off": ["wallpaper=w.jpg", { "w.jpg": jpg(1920, 1080, 0xc0, { cut: 1 }) }],
    "a program in a look": ["theme=t.halotheme", { "t.halotheme": "accent=FF0000\n", "README": "\x7fELF\x02\x01\x01" }],
    "a theme with a NUL": ["theme=t.halotheme", { "t.halotheme": "accent=FF0000\n\0" }],
    "a wallpaper over 4 MiB": ["wallpaper=w.jpg", { "w.jpg": Buffer.concat([jpg(1920, 1080), Buffer.alloc(4 * 1024 * 1024)]) }],
    "a sound of 44.1 kHz": ["boot_sound=s.wav", { "s.wav": wav(100, { rate: 44100 }) }],
    "a mono sound": ["boot_sound=s.wav", { "s.wav": wav(100, { channels: 1 }) }],
    "a sound over 6 s": ["boot_sound=s.wav", { "s.wav": wav(48000 * 6 + 1) }],
    "a sound with a wrong length": ["boot_sound=s.wav", { "s.wav": wav(100, { data: 4000 }) }],
    "an empty sound": ["boot_sound=s.wav", { "s.wav": wav(0) }],
    "a font folder without a sheet": ["font_bf=f", { "f/README": "x" }],
    "a font sheet of 5 pages": ["font_bf=f", { "f/font_36x54.png": png(180, 13824) }],
    "a font sheet with another height": ["font_bf=f", { "f/font_36x54.png": png(36, 13823) }],
    "INAV with one page": ["font_inav=f", { "f/font_36x54.png": png(36, 13824) }]
};
for (const [name, [line, files]] of Object.entries(BAD_LOOKS)) test("refused: " + name, () => refuseLater(look(line, files)));

function elf(o = {}) {
    const x = Buffer.alloc(200);
    x.write("\x7fELF\x02\x01\x01", 0, "latin1");
    x.writeUInt16LE(o.machine || 183, 18); x.writeBigUInt64LE(64n, 32); x.writeUInt16LE(56, 54); x.writeUInt16LE(o.count || 1, 56);
    const loader = o.loader || "/system/bin/linker64\0";
    x.writeUInt32LE(3, 64); x.writeBigUInt64LE(130n, 72); x.writeBigUInt64LE(BigInt(loader.length), 96); x.write(loader, 130);
    return x;
}

test("a program is a script or an arm64 program for Android", async () => {
    const pack = (data, name = "bin/x", more = []) => C.readPackage(zip([{ name: "mod.conf", data: HEAD + "run=" + name + "\n" }, { name, data }, ...more]));
    assert.match((await pack(elf())).contents[0], /compiled/);
    await refuseLater(pack(elf({ machine: 62 })), /arm64/);
    await refuseLater(pack(elf({ loader: "/lib/ld-linux-aarch64.so.1\0" })), /another system/);
    await refuseLater(pack(elf({ count: 60000 })), /cut off/);
    await refuseLater(pack(elf().subarray(0, 60)), /arm64/);
    await refuseLater(pack("#!/bin/sh\n"), /arm64/);
    await refuseLater(pack(elf(), "x.sh"), /neither/);
    await refuseLater(pack("echo hi\r\n", "x.sh"), /Windows line ends/);
    await refuseLater(pack("echo\n. \"$HALO_MOD_RUN.settings\"\n", "x.sh"), /as commands/);
    await refuseLater(pack("echo\n", "x.sh", [{ name: "lib/y", data: elf({ machine: 40 }) }]), /arm64/);
    await refuseLater(C.readPackage(zip([CONF])), /not in the package/);
    await refuseLater(C.readPackage(zip([CONF, { name: "main.sh" }])), /empty/);
});

test("the word for a wallpaper that is no JPEG says what to do", async () => {
    refuse(() => C.parseConf(bytes(HEAD + "wallpaper=w.png\n")), /baseline JPEG/);
    await refuseLater(look("wallpaper=w.jpg", { "w.jpg": png(1920, 1080) }), /baseline JPEG/);
});

test("no text of a mod makes the page stop", async () => {
    const t = Date.now(), n = 1000000;
    for (const more of ["\n".repeat(n) + "x\n", " ".repeat(n) + "\n", ". " + " ".repeat(n) + "\n", ". " + "RUN".repeat(300000) + "\n"])
        await C.readPackage(zip([CONF, { name: "main.sh", data: "echo\n" + more }]));
    assert.strictEqual(C.parseResult("\r".repeat(n) + "x\n" + " ".repeat(n) + "x\r\r\nok\r\r\n").lines[1].length, n + 1);
    assert.strictEqual(C.parseResult("err a" + " ".repeat(n) + "b").ok, false);
    assert.ok(Date.now() - t < 5000, (Date.now() - t) + " ms");
    for (const line of [". \"$HALO_MOD_RUN.settings\"", "\t source  ${HALO_MOD_RUN}.settings", ". \"$HALO_MOD_RUN\".action", ". $HALO_GUI"])
        await refuseLater(C.readPackage(zip([CONF, { name: "main.sh", data: "echo\n\n" + line + "\n" }])), /as commands/);
    await C.readPackage(zip([CONF, { name: "main.sh", data: "cat < $HALO_MOD_RUN.settings\n.\n$HALO_GUI\n" }]));
});

// ---- the catalogue

const H = "a".repeat(64);
const entry = (o) => ({ id: "abc", version: "1.0.0", name: "Abc", author: "Me", licence: "MIT", about: "x", homepage: "", halo: "0.9.193",
    models: ["g2"], kind: "program", file: "abc-1.0.0.halomod", size: 1000, sha256: H, files_sha256: H, source: "https://github.com/a/b", commit: "0".repeat(40), ...o });
const index = (mods, blocked = []) => ({ format: 1, serial: 7, date: "2026-12-27", mods, blocked });

test("the catalogue: good, damaged, hostile", () => {
    const ok = C.checkIndex(index([entry(), entry({ id: "abd", file: "abd-1.0.0.halomod", homepage: "javascript:alert(1)", source: "https://a\"b" })]));
    assert.strictEqual(ok.mods.length, 2);
    assert.strictEqual(ok.mods[1].homepage + ok.mods[1].source, "");
    const bad = [{ file: "../x.halomod" }, { file: "https://a/abc-1.0.0.halomod" }, { file: "abc-1.0.1.halomod" }, { sha256: "x" }, { size: -1 }, { size: "9" },
        { kind: "gui" }, { models: [] }, { models: ["g3"] }, { version: "1" }, { id: "__proto__" }, { name: "A\u202eb" }, { halo: "1" }];
    assert.strictEqual(C.checkIndex(index(bad.map(entry).concat(null, 5))).skipped, bad.length + 2);
    for (const raw of [null, [], {}, { ...index([]), format: 2 }, { ...index([]), serial: "7" }, { ...index([]), serial: -1 }, { ...index([]), serial: 0 }, { ...index([]), serial: 2147483648 }, { ...index([]), blocked: undefined },
        index([entry(), entry()]), index([], [{ id: "abc", version: "*", reason: "x" }]), index([], [{ id: "abc", version: "all", reason: "a\nserial=0" }]),
        index([], [{ id: "abc", version: "all", reason: " " }])]) refuse(() => C.checkIndex(raw));
});

test("withdrawn mods: the file for the goggles, and the reason", () => {
    const i = C.checkIndex(index([], [{ id: "abc", version: "all", reason: "crashes" }, { id: "abd", version: "1.0.0", reason: "bad font" }]));
    assert.strictEqual(C.blockedText(i), "serial=7\nabc all crashes\nabd 1.0.0 bad font\n");
    assert.strictEqual(C.blockedReason(i, "abc", "9.9.9"), "crashes");
    assert.strictEqual(C.blockedReason(i, "abd", "1.0.0"), "bad font");
    assert.strictEqual(C.blockedReason(i, "abd", "1.0.1"), "");
});

test("a package counts as reviewed only when everything matches", async () => {
    const pkg = await C.readPackage(zip([CONF, MAIN]));
    const right = { sha256: pkg.sha256, files_sha256: pkg.files_sha256 };
    assert.strictEqual(C.sourceOf(pkg, C.checkIndex(index([entry(right)]))), "catalogue");
    for (const o of [{ ...right, sha256: H }, { ...right, files_sha256: H }, { ...right, version: "1.0.1", file: "abc-1.0.1.halomod" }, { ...right, id: "abd", file: "abd-1.0.0.halomod" }])
        assert.strictEqual(C.sourceOf(pkg, C.checkIndex(index([entry(o)]))), "file");
    assert.strictEqual(C.sourceOf(pkg, null), "file");
    const folder = Object.assign(C.checkIndex(index([entry(right)])), { local: true });      /* nobody vouches for it */
    assert.strictEqual(C.sourceOf(pkg, folder), "file");
    assert.strictEqual(C.listed(pkg, folder), true);
    assert.strictEqual(C.listed(pkg, null), false);
    assert.strictEqual(C.checkIndex({ ...index([]), serial: 2147483647, local: true }).local, undefined);
});

test("a blocked mod: the update is offered when there is one, else it should go", () => {
    const g = { version: "0.9.193", model: "g2" }, mod = (o) => ({ id: "abc", version: "1.0.0", enabled: false, reason: "", ...o });
    const at = (v, blocked, o) => C.checkIndex(index([entry({ version: v, file: "abc-" + v + ".halomod", ...o })], blocked));
    const one = [{ id: "abc", version: "1.0.0", reason: "burns battery" }], all = [{ id: "abc", version: "all", reason: "burns battery" }];
    const card = (m, i) => { const u = C.updateFor(m, i, g), why = C.blockedWhy(m, i); return [u && u.entry.version, C.modWords(m, "program", "", why, u)]; };
    for (const m of [mod(), mod({ enabled: true }), mod({ reason: "blocked: burns battery" })]) {
        const [v, w] = card(m, at("1.1.0", one));
        assert.deepStrictEqual([v, w.text, w.tone], ["1.1.0", m.enabled ? "Blocked, but still on" : "Blocked", "bad"]);
        assert.ok(w.more.endsWith("burns battery. " + (m.enabled ? "Switch it off. " : "") + "Version 1.1.0 replaces it and keeps your settings."), w.more);
    }
    for (const [m, i, v] of [[mod(), at("1.1.0", all), null], [mod(), at("1.0.0", one), null], [mod({ reason: "blocked: x" }), null, null],
        [mod(), at("1.1.0", one, { halo: "0.9.999" }), "1.1.0"]]) {                      /* it does not fit: no promise */
        const [got, w] = card(m, i);
        assert.strictEqual(got, v);
        assert.strictEqual(w.text, "Blocked");
        assert.match(w.more, /Please remove it\.$/);
    }
    assert.match(C.updateFor(mod(), at("1.1.0", one, { halo: "0.9.999" }), g).cannot, /Needs HaloOS/);
    assert.deepStrictEqual([C.updateFor(mod(), at("0.9.0", one), g).newer, C.updateFor(mod(), at("0.9.0"), g)], [false, null]);   /* back to an older one */
    assert.strictEqual(C.updateFor(mod(), at("1.1.0"), g).newer, true);
    assert.strictEqual(C.updateFor(mod(), at("1.1.0", [{ id: "abc", version: "1.1.0", reason: "x" }]), g), null);
});

test("after an installation, what is on the goggles decides", () => {
    const pkg = { files_sha256: H }, now = { files_sha256: H, source: "file" }, old = { files_sha256: "b".repeat(64), source: "file" };
    const came = (r, before, after) => C.installOutcome({ ok: false, reason: r }, before, after, pkg);
    assert.deepStrictEqual(C.installOutcome({ ok: true, reason: "" }, null, now, pkg), { ok: true, note: "" });
    assert.deepStrictEqual(came("installed, but did not start", old, now), { ok: true, note: "installed, but did not start" });
    for (const r of ["did not start", "no answer", "The USB connection broke off"]) {
        assert.strictEqual(came(r, null, now).ok, true);
        assert.strictEqual(came(r, old, now).ok, true);
        assert.strictEqual(came(r, { ...now, source: "catalogue" }, now).ok, true);
        for (const [before, after] of [[null, null], [old, old], [now, now]]) assert.strictEqual(came(r, before, after).ok, false);
    }
});

test("does it fit these goggles, and does it need a replace", () => {
    const g = { version: "0.9.193-dev", model: "integra" };
    assert.strictEqual(C.whyNot({ models: ["g2"] }, g), "Not for the Goggles Integra");
    assert.strictEqual(C.whyNot({ models: ["g2", "integra"], halo: "0.10.0" }, g), "Needs HaloOS 0.10.0 or newer");
    assert.strictEqual(C.whyNot({ models: ["integra"], halo: "0.9.193" }, g), "");
    assert.strictEqual(C.replaceNeed(null, "1.0.0", "file"), "");
    assert.strictEqual(C.replaceNeed({ source: "catalogue", version: "1.0.0" }, "2.0.0", "file"), "catalogue");
    assert.strictEqual(C.replaceNeed({ source: "file", version: "1.10.0" }, "1.9.0", "file"), "older");
    assert.strictEqual(C.replaceNeed({ source: "file", version: "1.9.0" }, "1.10.0", "catalogue"), "");
});

// ---- the goggles' command lines

test("only checked words reach the root shell", () => {
    assert.strictEqual(C.commandLine({ cmd: "enable", id: "abc" }), "sh /blackbox/halo/halo_mods.sh enable abc </dev/null 2>/dev/null");
    assert.strictEqual(C.commandLine({ cmd: "set", id: "abc", key: "corner", value: 11 }), "sh /blackbox/halo/halo_mods.sh set abc corner 11 </dev/null 2>/dev/null");
    assert.strictEqual(C.commandLine({ cmd: "set", id: "abc", key: "s", value: "on" }), "sh /blackbox/halo/halo_mods.sh set abc s on </dev/null 2>/dev/null");
    assert.strictEqual(C.commandLine({ cmd: "act", id: "abc", key: "reset" }), "sh /blackbox/halo/halo_mods.sh act abc reset </dev/null 2>/dev/null");
    assert.strictEqual(C.commandLine({ cmd: "pause" }), "sh /blackbox/halo/halo_mods.sh pause </dev/null 2>/dev/null");
    for (const c of [{ cmd: "enable", id: "a;reboot" }, { cmd: "enable", id: "abc\n" }, { cmd: "enable" }, { cmd: "enable", id: ["abc"] }, { cmd: "act", id: "abc", key: "$(x)" },
        { cmd: "set", id: "abc", key: "s", value: "Top left" }, { cmd: "set", id: "abc", key: "s", value: "12" }, { cmd: "set", id: "abc", key: "s" },
        { cmd: "commit" }, { cmd: "reboot" }, { cmd: "" }, {}]) refuse(() => C.commandLine(c));
    assert.strictEqual(C.commitLine("abc.0123abcd", "file", H, true), "sh /blackbox/halo/halo_mods.sh commit abc.0123abcd file " + H + " replace </dev/null 2>/dev/null");
    for (const a of [["abc", "file", H], ["abc.0123ABCD", "file", H], ["../abc.0123abcd", "file", H], ["abc.0123abcd", "reviewed", H], ["abc.0123abcd", "file", "x"]])
        refuse(() => C.commitLine(...a));
    assert.match(C.newStage("abc"), /^abc\.[0-9a-f]{8}$/);
    refuse(() => C.unstageLine("../.."));
    refuse(() => C.stageLines("abc.0123abcd", ["a b"]));
    const many = C.stageLines("abc.0123abcd", ["mod.conf", ...Array.from({ length: 199 }, (_, i) => "a".repeat(30) + "/" + "b".repeat(30) + "/" + i + "c".repeat(30) + "/x")]);
    assert.ok(many.every((l) => l.length < 3500));
    assert.ok(C.stateLine().length < 3500);
});

test("official add-ons: the form of the signature, and that they count as reviewed", async () => {
    const sig = "halo-official 1\nkey=" + "0".repeat(8) + "\nsig=" + "0".repeat(128) + "\n", conf = HEAD.replace("name=Abc", "name=HaloOS part") + "addon=1\n";
    const zip = (files) => C.makeZip(new Map(Object.entries(files).map(([n, t]) => [n, bytes(t)])));
    const pkg = await C.readPackage(await zip({ "mod.conf": conf, "official.sig": sig, "p1/x.img": "1" }));
    assert.strictEqual(pkg.kind, "addon");
    assert.strictEqual(C.sourceOf(pkg, null), "catalogue");
    assert.match(pkg.contents[0], /part for HaloOS/);
    const own = await C.readPackage(await zip({ "mod.conf": conf, "p1/x.img": "1" }));           /* without a signature: not approved */
    assert.strictEqual(C.sourceOf(own, null), "file");
    assert.ok(C.reservedProblem(own.conf) && C.replaceNeed({ source: "catalogue", version: "1.0.0" }, "2.0.0", C.sourceOf(own, null)) === "catalogue");
    await refuseLater(C.readPackage(await zip({ "mod.conf": conf, "official.sig": sig + "x" })), /damaged/);
    await refuseLater(C.readPackage(await zip({ "mod.conf": conf, "official.sig": sig, "bin/x": "echo" })), /arm64/);
    assert.match(C.reasonWords("not signed by HaloOS"), /did not sign/);
});

test("signed by its author: the PC tool's signature fits here, and a changed file does not", async () => {
    const zip = (files) => C.makeZip(new Map(Object.entries(files).map(([n, t]) => [n, bytes(t)])));
    const files = { "mod.conf": "halomod=1\nid=abc\nname=Abc\nversion=1.0.0\nauthor=Me\nlicence=MIT\nrun=main.sh\n", "main.sh": "exit 0\n" };
    const key = "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025";
    const sig = "halo-author 1\nkey=" + key + "\nsig=dd3d927f710e4b5406411d53976abf246b270c9dc8c45fda4bcbe655e65c593b" +
        "3fb4b317b16dbcd321c637a2d4e31c4849fc146752801e6c7ad6ca460aedb300\n";
    const pkg = await C.readPackage(await zip({ ...files, "author.sig": sig }));
    assert.strictEqual(pkg.author_key, key);
    assert.strictEqual(C.shortKey(key), "fc51 cd8e");
    assert.strictEqual(C.sourceOf(pkg, null), "file");                       /* it is no review */
    assert.strictEqual((await C.readPackage(await zip(files))).author_key, "");
    await refuseLater(C.readPackage(await zip({ ...files, "main.sh": "exit 1\n", "author.sig": sig })), /changed after/);
    await refuseLater(C.readPackage(await zip({ ...files, more: "1", "author.sig": sig })), /changed after/);
    await refuseLater(C.readPackage(await zip({ ...files, "author.sig": sig.slice(0, -2) + "\n" })), /damaged/);
    const have = { source: "file", version: "1.0.0", author_key: key };
    assert.strictEqual(C.replaceNeed(have, "1.1.0", "file", key), "");
    assert.strictEqual(C.replaceNeed(have, "1.1.0", "file", ""), "author");
    assert.strictEqual(C.replaceNeed(have, "1.1.0", "file", "0".repeat(64)), "author");
    assert.strictEqual(C.replaceNeed(have, "1.1.0", "catalogue", ""), "");
    assert.strictEqual(C.replaceNeed({ ...have, author_key: "" }, "1.1.0", "file", key), "");
});

test("answers: the last line decides", () => {
    assert.deepStrictEqual(C.parseResult("working\r\r\nok\r\n"), { ok: true, reason: "", lines: ["working"] });
    assert.strictEqual(C.parseResult("err needs HaloOS 0.9.190\n").reason, "needs HaloOS 0.9.190");
    for (const t of ["", "\n", "okay\n", "ok\nmore\n", "sh: halo_mods.sh: No such file or directory\n", "err\n", "err \n"])
        assert.strictEqual(C.parseResult(t).ok, false, JSON.stringify(t));
});

const hex = (t) => Buffer.from(t, "latin1").toString("hex").replace(/(.{32})/g, "$1\n").replace(/([0-9a-f]{2})/g, " $1").trimEnd() + "\n";

test("the state: as printed, with junk, and with a mod that lies", () => {
    const conf = PROG + "switch=s|S|on\nchoice=c|C|A,B|A\npanel=text\n";
    const text = "@api\nhalo_mods 1 0.9.193 g2\nok\n@list\nabc\t1.0.0\t1\t0\t-\tcatalogue\t" + H + "\tAbc\nbad line\nxyz\t1.0.0\t0\t0\tcrashed\tfile\t" + H + "\tX\nok\n" +
        "@off\n@held\n01\n@serial\n" + hex("serial=9\nbad all it crashes") + "@conf abc\n" + hex(conf) + "@set abc\n" + hex("s=off\nc=B\npanel=4\n@end\n") + "@conf xyz\nnot hex\n@set xyz\n@end\n";
    for (const t of [text, text.replace(/\n/g, "\r\n")]) {
        const s = C.parseState(t);
        assert.strictEqual(s.error, "");
        assert.deepStrictEqual([s.api, s.version, s.model, s.paused, s.serial, s.mods.length], [1, "0.9.193", "g2", "held", 9, 2]);
        assert.strictEqual(C.latin1(C.fromBase64(s.mods[0].conf)), conf);
        assert.deepStrictEqual(C.rowValues(C.parseConf(C.fromBase64(s.mods[0].conf)), s.mods[0].settings), { s: "off", c: 1, panel: 4 });
        assert.strictEqual(s.mods[1].reason, "crashed");
        assert.strictEqual(s.mods[1].conf, "");
    }
    assert.strictEqual(C.parseState("@none\n").error, "no mods");
    assert.strictEqual(C.parseState(text.slice(0, -6)).error, "no answer");
    assert.strictEqual(C.parseState("").error, "no answer");
    assert.strictEqual(C.parseState("@api\nsh: syntax error\n@list\nok\n@end\n").error, "no answer");
    assert.strictEqual(C.parseState(text.replace("@off\n", "@off\n" + hex("safe\n"))).paused, "safe");
    assert.strictEqual(C.parseState(text.replace("@off\n", "@off\n" + hex("pause\n"))).paused, "pause");
});

test("settings that do not fit fall back to the default", () => {
    const conf = C.parseConf(bytes(PROG + "switch=s|S|on\nchoice=c|C|A,B|B\npanel=16,16\n"));
    assert.deepStrictEqual(C.rowValues(conf, { s: "yes", c: "Z", panel: "9" }), { s: "on", c: 1, panel: 2 });
    assert.deepStrictEqual(C.rowValues(conf, null), { s: "on", c: 1, panel: 2 });
});

test("does a mod stay on after an install", () => {
    const pkg = (version, kind) => ({ kind, conf: { version } }), on = { enabled: true, source: "catalogue", version: "1.0.0" };
    assert.strictEqual(C.staysOn(on, true, pkg("1.0.1", "program"), "catalogue"), true);
    assert.strictEqual(C.staysOn(on, false, pkg("1.0.1", "look"), "catalogue"), true);
    assert.strictEqual(C.staysOn(on, false, pkg("1.0.1", "program"), "catalogue"), false);       /* a program was added */
    assert.strictEqual(C.staysOn(on, true, pkg("1.0.1", "program"), "file"), false);
    assert.strictEqual(C.staysOn({ ...on, source: "file" }, true, pkg("1.0.1", "program"), "catalogue"), false);
    assert.strictEqual(C.staysOn(on, true, pkg("1.0.0", "program"), "catalogue"), false);
    assert.strictEqual(C.staysOn({ ...on, enabled: false }, true, pkg("1.0.1", "program"), "catalogue"), false);
    assert.strictEqual(C.staysOn(null, false, pkg("1.0.1", "program"), "catalogue"), false);
});

test("the state of a mod in words", () => {
    const mod = (o) => ({ enabled: true, running: false, reason: "", ...o }), w = (m, kind, paused) => C.modWords(m, kind, paused, C.blockedWhy(m, null), null).text;
    assert.strictEqual(w(mod({ running: true }), "program", ""), "On, running");
    assert.strictEqual(w(mod({}), "program", ""), "On, not running");
    assert.strictEqual(w(mod({}), "program", "held"), "On, but held back");
    /* one that fills the screen never starts by itself: it says where to open it */
    const game = C.modWords(mod({}), "program", "", "", null, true);
    assert.strictEqual(game.text, "On"); assert.match(game.more, /Open it on the goggles/);
    assert.strictEqual(C.modWords(mod({}), "program", "held", "", null, true).text, "On, but held back");
    assert.strictEqual(w(mod({}), "look", "held"), "On");
    assert.strictEqual(w(mod({ reason: "held after a crash" }), "look", ""), "On, but not working");
    assert.match(C.reasonWords("held after a crash"), /off and on again/);
    assert.strictEqual(w(mod({ enabled: false }), "look", ""), "Off");
    assert.strictEqual(w(mod({ enabled: false, reason: "crashed" }), "program", ""), "Switched off by HaloOS");
    assert.strictEqual(w(mod({ enabled: false, reason: "blocked: bad" }), "program", ""), "Blocked");
    assert.strictEqual(C.reasonWords("blocked: bad"), "This version is blocked: bad.");
    for (const r of ["crashed", "too much CPU", "too much memory", "too much storage", "files changed", "not for this model"]) assert.ok(C.reasonWords(r).length > r.length + 10, r);
    assert.strictEqual(C.reasonWords("needs HaloOS 0.9.190"), "It needs HaloOS 0.9.190 or newer.");
    assert.strictEqual(C.reasonWords("constructor"), "Constructor.");
    for (const p of ["pause", "held", "safe", "something new"]) assert.strictEqual(C.pausedWords(p).length, 2);
    assert.strictEqual(C.pausedWords(""), null);
});

test("free space from df", () => {
    assert.strictEqual(C.freeBytes("Filesystem     1K-blocks    Used Available Use% Mounted on\n/dev/block/x   3980000 3900000     80000  98% /blackbox\nok\n"), 80000 * 1024);
    assert.strictEqual(C.freeBytes("ok\n"), -1);
});
