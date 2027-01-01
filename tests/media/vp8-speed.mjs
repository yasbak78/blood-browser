// node tests/media/vp8-speed.mjs BLOOD_EXE
// Measure the isolated release decoder on freshly generated motion clips.
// Neither ffmpeg, the demuxer nor painting is inside the timed interval.
import {execFileSync} from 'node:child_process'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import {fileURLToPath} from 'node:url'
import assert from 'node:assert/strict'

const blood = fs.realpathSync(process.argv[2])
const video = fileURLToPath(new URL('../../pkg/video/',import.meta.url))
const cwd = fs.mkdtempSync(path.join(os.tmpdir(),'vp8-speed-'))
const opts = {cwd,windowsHide:true,timeout:45000,encoding:'utf8',
  env:{...process.env,BLOOD_JOBS:'1',BLOOD_THREADS:'1'}}
try {
  for (const file of fs.readdirSync(video)) {
    if (file.endsWith('.blood') && !file.endsWith('_tests.blood') && file!=='package.blood')
      fs.copyFileSync(path.join(video,file),path.join(cwd,file))
  }
  for (const [size,rate] of [['320x240','400k'],['1280x720','2000k']]) {
    execFileSync('ffmpeg',['-nostdin','-v','error','-n','-f','lavfi','-i','testsrc2=size='+size+':rate=30:duration=1',
      '-threads','1','-c:v','libvpx','-deadline','realtime','-cpu-used','4','-lag-in-frames','0',
      '-b:v',rate,'-g','30',size+'.webm'],opts)
  }
  fs.writeFileSync(path.join(cwd,'package.blood'),'Package { name:"video", entry:"video.main" }\n')
  fs.writeFileSync(path.join(cwd,'main.blood'),`
namespace video
pub fn main() -> u8 needs { std.sys.Host } fails { std.sys.IoError } {
    for size in ["320x240","1280x720"] {
        let b = std.sys.Fs.read("$size.webm")?
        let .Ok(t) = try webm(b) else { return 2 }
        if t.samples.len() != 30 { return 3 }
        let d = Decoder.new()
        for pass in 0..3 {
            let index: u32 = 0
            for s in t.samples {
                let frame = b[s.at..s.at+s.size]
                let start = std.perf.now_ns()
                let .Ok(px) = try d.decode(frame,t.width,t.height,t.colour) else { return 4 }
                let elapsed = std.perf.now_ns()-start
                if px.len() != t.width.to_u64()*t.height.to_u64()*4 || px[3] != 255 { return 5 }
                if pass != 0 {
                    let check = px[px.len()/2]
                    std.sys.Stdio.write_out("$size $pass $index $elapsed $check\\n")?
                }
                index += 1
            }
        }
    }
    0
}
`)
  const output = execFileSync(blood,['run','--offline','--release','--no-color'],opts)
  for (const size of ['320x240','1280x720']) {
    const rows = output.trim().split(/\r?\n/).filter(s=>s.startsWith(size+' ')).map(s=>s.split(' '))
    assert.equal(rows.length,60)
    const times = rows.map(f=>Number(f[3])/1e6)
    assert.ok(times.every(x=>Number.isFinite(x) && x>0))
    const sorted = [...times].sort((a,b)=>a-b)
    const mean = times.reduce((a,b)=>a+b)/times.length
    const report = {size,frames:times.length,meanMs:mean,medianMs:sorted[29],p95Ms:sorted[56],
      maxMs:sorted.at(-1),fps:1000/mean,overBudget:times.filter(x=>x>1000/30).length}
    console.log(JSON.stringify(report))
  }
} finally {
  if (path.dirname(cwd)===path.resolve(os.tmpdir()) && path.basename(cwd).startsWith('vp8-speed-') && !fs.lstatSync(cwd).isSymbolicLink()) {
    fs.rmSync(cwd,{recursive:true,maxRetries:3})
  }
}
