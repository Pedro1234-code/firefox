// |jit-test| slow; --wasm-compiler=baseline; skip-if: !wasmStreamingEnabled() || typeof setBufferStreamParams !== "function"

// Cross the 16 MiB linker threshold with many independent function batches.
// Keep arithmetic live so Baseline emits native instructions across several
// 4 MiB scratch growth boundaries. Call functions at both ends after linking.
function largeModuleBytes() {
    function leb(n) {
        const result = [];
        do {
            const low = n & 127;
            n >>>= 7;
            result.push(n ? low | 128 : low);
        } while (n);
        return result;
    }

    const count = 1024;
    const body = [0]; // no extra locals
    for (let i = 0; i < 2350; i++) {
        body.push(32, 0, 65, 1, 106, 33, 0); // local 0 += 1
    }
    body.push(32, 0, 11);
    const fn = Uint8Array.from([...leb(body.length), ...body]);
    const funcs = [...leb(count), ...new Array(count).fill(0)];
    const names = [2, 1, 97, 0, 0, 1, 98, 0, ...leb(count - 1)];
    const codeSize = leb(count).length + count * fn.length;
    const header = [
        0, 97, 115, 109, 1, 0, 0, 0,
        1, 6, 1, 96, 1, 127, 1, 127,
        3, ...leb(funcs.length), ...funcs,
        7, ...leb(names.length), ...names,
        10, ...leb(codeSize), ...leb(count)
    ];
    const bytes = new Uint8Array(header.length + count * fn.length);
    bytes.set(header);
    for (let i = 0; i < count; i++) {
        bytes.set(fn, header.length + i * fn.length);
    }
    return bytes;
}

const bytes = largeModuleBytes();
setBufferStreamParams(0, 256 * 1024);
let results;
Promise.all([
    WebAssembly.compileStreaming(bytes),
    WebAssembly.compile(bytes)
]).then(modules => { results = modules; });
drainJobQueue();
assertEq(results.length, 2);
for (const compiled of results) {
    const instance = new WebAssembly.Instance(compiled);
    assertEq(instance.exports.a(1), 2351);
    assertEq(instance.exports.b(-2350), 0);
}
