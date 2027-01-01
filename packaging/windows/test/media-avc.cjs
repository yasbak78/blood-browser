// node media-avc.cjs BLOOD_EXE AVC_PROOF_EXE
// Run from a disposable directory. Build AVC_PROOF_EXE as in media-avc.c.
// Only the synthetic in-source fixture is parsed here. No user input path.
'use strict'
const fs = require('node:fs')
const path = require('node:path')
const {execFileSync} = require('node:child_process')
const blood = path.resolve(process.argv[2])
const proof = path.resolve(process.argv[3])
const video = path.resolve(__dirname, '../../../pkg/video')
const cwd = fs.mkdtempSync(path.join(process.cwd(), 'avc-'))
const opts = {cwd, timeout: 45000, windowsHide: true, stdio: 'inherit'}
for (const file of fs.readdirSync(video)) {
  if (file.endsWith('.blood') && file !== 'package.blood' && !file.endsWith('_tests.blood')) {
    fs.copyFileSync(path.join(video, file), path.join(cwd, file))
  }
}
const test = fs.readFileSync(path.join(video, 'mp4_tests.blood'), 'utf8')
const fixture = test.slice(0, test.indexOf('test "MP4'))
fs.writeFileSync(path.join(cwd, 'package.blood'), 'Package { name:"video", entry:"video.main" }\n')
fs.writeFileSync(path.join(cwd, 'main.blood'), fixture + `
pub fn main() -> u8 needs { std.sys.Host } fails { std.sys.IoError } {
    let b = red_mp4()
    let .Ok(t) = try mp4(b) else { return 2 }
    let out: Vec<u8> = []
    out.push_bytes(b"RED1")
    for i in 0..t.samples.len() {
        let .Ok(au) = try annex_b(b,t,i) else { return 3 }
        out.push_u32_le(au.len().to_u32())
        out.push_u32_le(t.samples[i].pts.to_u32())
        out.push_bytes(au)
    }
    let f = std.sys.Fs.open("red.units",.CreateNew)?
    let ok = (try std.sys.Fs.write_all(f,out)).is_ok()
    std.sys.Fs.close(move f)?
    if ok { 0 } else { 4 }
}
`)
execFileSync(blood, ['run', '--offline', '--no-color'], opts)
execFileSync(proof, ['red.units'], opts)
