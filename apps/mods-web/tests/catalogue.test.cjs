/* node --test tests/      Where a website's catalogue comes from: the server's newest one, or the one next to the page. */
"use strict";
const test = require("node:test");
const assert = require("node:assert");
const Core = require("../mods-core.js");

const entry = (version) => ({ id: "amber_night", version, name: "Amber night", author: "Example mod", licence: "MIT", about: "A look", homepage: "",
    halo: "0.9.193", models: ["g2", "integra"], kind: "look", file: "amber_night-" + version + ".halomod", size: 22,
    sha256: "a".repeat(64), files_sha256: "b".repeat(64), source: "", commit: "" });
const list = (serial, version, blocked) => JSON.stringify({ format: 1, serial, date: "2027-01-01", mods: version ? [entry(version)] : [], blocked: blocked || [] });
const SERVER = "../api/installer/mods/";

/* files: address -> text, a status, or an Error (no connection) */
function web(files) {
    const asked = [];
    const site = Core.webCatalogue(async (url) => {
        asked.push(url);
        const f = files[url];
        if (f instanceof Error) throw f;
        return f === undefined || typeof f === "number" ? new Response("{}", { status: f || 404 }) : new Response(f);
    }, [SERVER, ""]);
    return { site, asked };
}

test("the newest list counts, and its packages come from the same place", async () => {
    for (const [server, own, from, version] of [[3, 2, SERVER, "1.0.1"], [2, 3, "", "1.0.0"], [3, 3, SERVER, "1.0.1"]]) {
        const { site, asked } = web({ [SERVER + "index.json"]: list(server, "1.0.1"), "index.json": list(own, "1.0.0"),
            [SERVER + "amber_night-1.0.1.halomod"]: "new".padEnd(22), "amber_night-1.0.0.halomod": "old".padEnd(22) });
        const index = await site.index();
        assert.deepStrictEqual([index.serial, index.mods[0].version], [Math.max(server, own), version]);
        assert.strictEqual(new TextDecoder().decode(await site.package(index.mods[0])).trim(), from ? "new" : "old");
        assert.strictEqual(asked.pop(), from + index.mods[0].file);
    }
});

test("a new mod and a block are there without a new page", async () => {
    const files = { [SERVER + "index.json"]: list(2, "1.0.0"), "index.json": list(1) };
    const { site } = web(files);
    assert.strictEqual((await site.index()).mods.length, 1);
    files[SERVER + "index.json"] = list(3, "", [{ id: "amber_night", version: "all", reason: "test" }]);
    const index = await site.index();
    assert.deepStrictEqual([index.mods.length, Core.blockedReason(index, "amber_night", "1.0.0")], [0, "test"]);
});

test("one place that fails does not matter while the other one is there", async () => {
    for (const bad of [404, 500, new Error("offline"), "<!DOCTYPE html>", "{\"format\":1}"]) {
        assert.strictEqual((await web({ [SERVER + "index.json"]: bad, "index.json": list(1) }).site.index()).serial, 1);
        assert.strictEqual((await web({ [SERVER + "index.json"]: list(2), "index.json": bad }).site.index()).serial, 2);
    }
});

test("none at all is no catalogue, two that fail are an error", async () => {
    assert.strictEqual(await web({}).site.index(), null);
    await assert.rejects(web({ "index.json": new Error("offline"), [SERVER + "index.json"]: new Error("offline") }).site.index(), /could not be loaded/);
    await assert.rejects(web({ [SERVER + "index.json"]: "<html>" }).site.index(), /damaged/);
});

test("a package larger than the list says is refused", async () => {
    const { site } = web({ [SERVER + "index.json"]: list(2, "1.0.0"), [SERVER + "amber_night-1.0.0.halomod"]: "x".repeat(23) });
    await assert.rejects(site.package((await site.index()).mods[0]), /larger/);
});
