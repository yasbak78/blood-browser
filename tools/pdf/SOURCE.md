# PDF.js 6.5.438

[Tarball](https://registry.npmjs.org/pdfjs-dist/-/pdfjs-dist-6.5.438.tgz) · [registry metadata](https://registry.npmjs.org/pdfjs-dist/6.5.438)

    sha512-vg8Pw1x+AFKy4AMDvhuWl5cOYV8d698UoEANoFFhc79hqXDnZQqnOXoxw3HG907WHOg1JYOvLhP756boddFxpA==
    SHA-256
    7461aefcd27c4ef0dd76f9ca5760f09466eb6b3f934432670c12132e7b3d6faa  pdfjs-dist-6.5.438.tgz
    3a88402882cfa3e7e72c2c9b5149f52f0f88baf1c5b62aa11a41abdbc2072440  build/pdf.min.mjs
    1e64c8240e54735ec5913b37acd5134747799cb8c6bb3777c70adbc01232d2aa  build/pdf.worker.min.mjs
    70150223396487e1ccfef7eac61fc780074ad7fcc9e843b702a8a3bc23107494  wasm/jbig2_nowasm_fallback.js
    2855f1590e7fd7abbbf204cd13a5c09d30c92fe2c9313fb72b64aa763fe8b4f3  wasm/openjpeg_nowasm_fallback.js

Copyright Mozilla Foundation, Apache License 2.0. Distribute the attached LICENSE and the standard_fonts, cmaps and wasm licence files with the binary. The generator removes ESM export lists, substitutes about:blank for module URLs and scopes each module as a strict function. It preserves the original notices. Both scripts run inside the document using the local worker handler.

With WebAssembly disabled, PDF.js still imports JavaScript decoders for JBIG2 and JPEG 2000. The generator redirects that import to a local callback and turns the two default exports into strict function expressions. Only the requested decoder is inflated and compiled. No network URL or WebAssembly binary is used.

Zlib sizes in bytes are 515,747 for scripts, 539,658 for fonts, 980,079 for maps and 131,775 for decoders. Base64 literals occupy about 2.76 MiB altogether before compilation. Only the requested entries are inflated.

## Limits and checks

The transport and viewer both cap a response at 64 MiB. Only a completed response with a PDF signature in its first 1,024 bytes reaches PDF.js. The parser may repair a missing end marker. The viewer accepts up to 5,000 pages and keeps visible pages plus one neighbour on either side. Each canvas is scaled to at most 8 million pixels. The source image limit is the page memory budget divided by 16 bytes per pixel, or 50,331,648 pixels at the default 768 MiB. PDF.js can reduce large images through OffscreenCanvas before display. More complex pages can still exhaust the process budget.

Run `node tests/pdf/lifecycle.mjs` and `node tests/pdf/viewer.mjs EXE` after building. The optional `--script` mode tests the viewer as an ordinary local script, without native routing, isolation or the embedded asset callback.

## Update

Check [advisories](https://github.com/advisories?query=ecosystem%3Anpm+affects%3Apdfjs-dist) and the latest npm metadata. Download the release tarball as data. From the repository root run `node tools/pdf/pack.mjs FILE PUBLISHED_SHA512_SRI`. No package installation is involved. Review the module wrappers, binary data factory API and all licence files. Refresh these hashes, sizes and version and run the document viewer tests against the rebuilt binary.
