// |jit-test| skip-if: !wasmStreamingEnabled() || typeof setBufferStreamParams !== "function"

// A non-power-of-two code section followed by an observable custom section.
// Keep the code-size LEB split across chunks in one run.
function makeStreamingFixture() {
    const prefix = [
        0, 97, 115, 109, 1, 0, 0, 0,
        1, 5, 1, 96, 0, 1, 127,
        3, 2, 1, 0,
        7, 7, 1, 3, 114, 117, 110, 0, 0,
        10, 136, 128, 4, // 65544 bytes
        1, 132, 128, 4, 0 // one body, 65540 bytes, no locals
    ];
    const tail = [65, 42, 11, 0, 4, 1, 120, 17, 23];
    const bytes = new Uint8Array(prefix.length + 65536 + tail.length);
    bytes.set(prefix);
    bytes.fill(1, prefix.length, prefix.length + 65536); // nop
    bytes.set(tail, prefix.length + 65536);
    return bytes;
}

const input = makeStreamingFixture();
for (const size of [input.length, 65536, 30]) {
    setBufferStreamParams(0, size);
    let modules;
    Promise.all([
        WebAssembly.compileStreaming(input),
        WebAssembly.compile(input)
    ]).then(result => { modules = result; });
    drainJobQueue();
    assertEq(modules.length, 2);
    for (const module of modules) {
        assertEq(new WebAssembly.Instance(module).exports.run(), 42);
        const sections = WebAssembly.Module.customSections(module, "x");
        assertEq(sections.length, 1);
        assertEq(new Uint8Array(sections[0]).join(","), "17,23");
    }

    let rejected = false;
    WebAssembly.compileStreaming(input.slice(0, -10)).catch(() => {
        rejected = true;
    });
    drainJobQueue();
    assertEq(rejected, true);
}
