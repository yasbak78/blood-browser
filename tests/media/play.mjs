// node tests/media/play.mjs PATH_TO_WINDOWS_EXE
// Node 22+, ffmpeg on PATH. Only synthetic local inputs, a fresh disposable
// home and this browser's CDP pipe. No debugging listener or network grants.
import {spawn, execFileSync} from 'node:child_process'
import {createHash} from 'node:crypto'
import fs from 'node:fs'
import http from 'node:http'
import os from 'node:os'
import path from 'node:path'
import {inflateSync} from 'node:zlib'
import {setTimeout as delay} from 'node:timers/promises'
import assert from 'node:assert/strict'

if (process.platform !== 'win32' || !process.argv[2]) throw Error('usage: node play.mjs BROWSER_EXE on Windows')
const exe = fs.realpathSync(process.argv[2])
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'media-test-'))
const home = path.join(root, 'home')
const env = Object.fromEntries(Object.entries(process.env).filter(([k]) =>
  /^(SystemRoot|windir|Path|ProgramFiles.*|ComSpec|SystemDrive|PATHEXT|NUMBER_OF_PROCESSORS)$/i.test(k)))
Object.assign(env, {TEMP:root, TMP:root, USERPROFILE:home, HOME:home, APPDATA:path.join(home,'Roaming'),
  LOCALAPPDATA:path.join(home,'Local'), BLOOD_TRANSFER_ROOT:path.join(root,'transfer')})
for (const dir of [env.APPDATA,env.LOCALAPPDATA,env.BLOOD_TRANSFER_ROOT]) fs.mkdirSync(dir,{recursive:true})
const opts = {cwd:root, windowsHide:true, env}
const files = new Map()
function add(url, type, bytes) { files.set(url, {type,bytes}) }
function fixture(name, type, args) {
  execFileSync('ffmpeg',['-nostdin','-v','error','-n',...args,'-threads','1',name],{...opts, timeout:15000})
  const b = fs.readFileSync(path.join(root,name))
  add('/'+name,type,b)
  return b
}
function fixtures() {
  // Reproduce proof/bench/fixtures.cjs rather than depending on a checkout of the benchmark.
  const source = (colour,size='96x64') => ['-f','lavfi','-i','color=c='+colour+':size='+size+':rate=15:duration=0.8']
  for (const [ext,codec] of [['webm','libvpx'],['mp4','libx264']]) {
    const b = fixture('red.'+ext,'video/'+ext,[...source('red'),'-c:v',codec])
    fixture('blue.'+ext,'video/'+ext,[...source('blue'),'-c:v',codec])
    // Relabel the same YUV samples (81,90,240), without scaling them.
    fixture('marked.'+ext,'video/'+ext,[...source('red'),'-vf','setparams=range=full:colorspace=bt709',
      '-pix_fmt','yuv420p','-colorspace','bt709','-color_range','pc','-c:v',codec])
    add('/cut.'+ext,'video/'+ext,b.subarray(0,Math.floor(b.length/2)))
    add('/bad.'+ext,'video/'+ext,Buffer.from('invalid'))
  }
  // Audio-first muxing prevents a parser from simply choosing track zero.
  for (const [audio,video,ext] of [['aac','libx264','mp4'],['libopus','libvpx','webm'],['libvorbis','libvpx','webm']]) {
    fixture(audio+'.'+ext,'video/'+ext,[...source('red'),'-f','lavfi','-i','anullsrc=r=48000:cl=mono:d=0.8',
      '-map','1:a','-map','0:v','-c:a',audio,'-c:v',video])
  }
  fixture('hd.mp4','video/mp4',[...source('red','1920x1080'),'-c:v','libx264','-preset','ultrafast'])
  const wav = fixture('sample.wav','audio/wav',['-f','lavfi','-i',
    'anoisesrc=amplitude=0.04:sample_rate=16000:duration=0.6:seed=43','-c:a','pcm_s16le'])
  add('/bad.wav','audio/wav',Buffer.from('invalid'))
  add('/cut.wav','audio/wav',wav.subarray(0,64))
  add('/','text/html',Buffer.from('<!doctype html><style>body{margin:0;background:white}video{display:block;width:96px;height:64px}</style><body>'))
  add('/left','text/html',Buffer.from('<!doctype html><title>left</title><body>left'))
}

function pipe(child) {
  let next = 0, tail = Buffer.alloc(0), stopped
  const calls = new Map()
  function stop(err) {
    stopped = err
    for (const cb of calls.values()) cb({error:err})
    calls.clear()
  }
  child.on('error',stop).on('exit',code=>stop(Error('browser exit '+code)))
  const [input,output] = child.stdio.slice(3)
  input.on('error',stop)
  output.on('error',stop).on('end',()=>stop(Error('pipe closed'))).on('data',chunk=>{
    tail = Buffer.concat([tail,chunk])
    if (tail.length > 16*1024*1024) return stop(Error('oversize CDP message'))
    for (let i; (i=tail.indexOf(0))>=0;) {
      const msg = tail.subarray(0,i)
      tail = tail.subarray(i+1)
      if (!msg.length) continue
      try {
        const m = JSON.parse(msg)
        calls.get(m.id)?.(m)
        calls.delete(m.id)
      } catch (e) { stop(e) }
    }
  })
  return (method,params={},sessionId)=>new Promise((resolve,reject)=>{
    if (stopped) return reject(stopped)
    const id = ++next
    const timer = setTimeout(()=>{ calls.delete(id); reject(Error(method+' timeout')) },10000)
    calls.set(id,m=>{
      clearTimeout(timer)
      if (m.error) reject(Error(method+' '+m.error.message))
      else resolve(m.result)
    })
    input.write(JSON.stringify({id,method,params,sessionId})+'\0')
  })
}

// Only CDP's own 8-bit, noninterlaced PNG. Undo scanline filters through the sampled row.
function pixel(data,x,y) {
  const p = Buffer.from(data,'base64')
  assert.equal(p.toString('ascii',1,4),'PNG')
  const width = p.readUInt32BE(16), height = p.readUInt32BE(20), n = p[25]===6 ? 4 : 3
  assert.ok(width>x && height>y && width<=4096 && height<=4096 && p[24]===8 && [2,6].includes(p[25]) && p[28]===0)
  const pieces = []
  for (let at=8;at+12<=p.length;) {
    const size = p.readUInt32BE(at)
    if (p.toString('ascii',at+4,at+8)==='IDAT') pieces.push(p.subarray(at+8,at+8+size))
    at += 12+size
  }
  const stride = width*n+1, b = inflateSync(Buffer.concat(pieces),{maxOutputLength:stride*height})
  assert.equal(b.length,stride*height)
  for (let row=0;row<=y;row++) {
    const j = row*stride, f = b[j]
    assert.ok(f<=4)
    for (let i=j+1;i<j+1+(x+1)*n;i++) {
      const l = i>j+n ? b[i-n] : 0, u = row ? b[i-stride] : 0, ul = row && i>j+n ? b[i-stride-n] : 0
      const a = Math.abs(u-ul), d = Math.abs(l-ul), c = Math.abs(l+u-2*ul)
      const paeth = a<=d && a<=c ? l : d<=c ? u : ul
      b[i] += [0,l,u,(l+u)>>1,paeth][f]
    }
  }
  return Array.from(b.subarray(y*stride+1+x*n,y*stride+1+x*n+3))
}

// Collect counters only for this process tree. Compare process identities too,
// so a crashed or restarted page cannot pass the idle check.
function metrics(pid) {
  const ps = [
    '$ids=@('+pid+'); $rows=@(); while($ids.Count){ $more=@(); foreach($id in $ids){',
    '$p=Get-CimInstance Win32_Process -Filter "ProcessId=$id" -Property ProcessId,CreationDate,PrivatePageCount,KernelModeTime,UserModeTime;',
    'if($p){$rows+=@{id="$id-$($p.CreationDate.Ticks)"; bytes=[long]$p.PrivatePageCount; ticks=([long]$p.KernelModeTime+[long]$p.UserModeTime)};',
    '$more+=@(Get-CimInstance Win32_Process -Filter "ParentProcessId=$id" -Property ProcessId | ForEach-Object {$_.ProcessId})}',
    '}; $ids=$more }; ConvertTo-Json -Compress -InputObject $rows'
  ].join(' ')
  const data = execFileSync('powershell.exe',['-NoProfile','-NonInteractive','-Command',ps],{...opts,encoding:'utf8',timeout:8000})
  const rows = JSON.parse(data)
  assert.ok(rows.length && rows[0].id.startsWith(pid+'-'))
  return {ids:rows.map(r=>r.id).sort(), bytes:rows.reduce((s,r)=>s+r.bytes,0), cpuMs:rows.reduce((s,r)=>s+r.ticks,0)/10000}
}

// This function runs in the test document.
function install() {
  window.players = []
  window.waitFor = async fn=>{
    const until = performance.now()+3500
    while (!fn()) {
      if (performance.now()>until) throw Error('condition timeout')
      await new Promise(resolve=>setTimeout(resolve,12))
    }
  }
  window.play = async (name,loop=false)=>{
    const m = document.createElement(name.endsWith('.wav')?'audio':'video')
    m.muted = true
    m.loop = loop
    m.playsInline = true
    const events = new Set()
    for (const event of ['loadedmetadata','loadeddata','canplay','playing']) m.addEventListener(event,()=>events.add(event),{once:true})
    m.src = '/'+name
    players.push(m)
    document.body.appendChild(m)
    await m.play()
    await waitFor(()=>events.size===4 && (m.currentTime>0.08 || m.ended))
    return m
  }
  window.sample = v=>{
    const ctx = document.createElement('canvas').getContext('2d')
    ctx.drawImage(v,0,0)
    return Array.from(ctx.getImageData(16,16,1,1).data)
  }
  window.eventAfter = (m,name,action)=>new Promise((resolve,reject)=>{
    const timer = setTimeout(()=>reject(Error('missing '+name)),3500)
    m.addEventListener(name,()=>{clearTimeout(timer);resolve()},{once:true})
    action()
  })
  return true
}
function colour(rgb,blue=false) {
  assert.ok(rgb[blue?2:0]>210 && rgb[1]<40 && rgb[blue?0:2]<40 && (rgb.length===3 || rgb[3]===255),JSON.stringify(rgb))
}
function exactRed(pixel,expected) {
  assert.ok(pixel[3]===255 && expected.every((v,i)=>Math.abs(pixel[i]-v)<=3),
    'got '+pixel+' expected '+expected+' within three code values')
}
const server = http.createServer((req,res)=>{
  const f = files.get(req.url)
  if (!f) return res.writeHead(404).end()
  res.writeHead(200,{'Content-Type':f.type,'Content-Length':f.bytes.length,'Cache-Control':'no-store'})
  res.end(f.bytes)
})
let child,send,page,target
let failures = 0
async function test(label,fn) {
  try { const info=await fn(); console.log('PASS',label,info??'') }
  catch (e) { failures++; console.error('FAIL',label,e.message) }
}
async function evaluate(expression) {
  const r = await page('Runtime.evaluate',{expression,returnByValue:true,awaitPromise:true,userGesture:true})
  if (r.exceptionDetails) throw Error(r.exceptionDetails.exception?.description || r.exceptionDetails.text)
  return r.result.value
}
async function run(fn,...args) {
  return evaluate('('+fn+')(...'+JSON.stringify(args)+')')
}
async function navigate(route='/') {
  const url = 'http://127.0.0.1:'+server.address().port+route
  const result = await page('Page.navigate',{url})
  assert.ok(!result.errorText,result.errorText)
  for (let i=0;i<60;i++) {
    if (await evaluate('location.href==='+JSON.stringify(url)+' && document.readyState==="complete"')) {
      if (route==='/') assert.equal(await run(install),true)
      return
    }
    await delay(40)
  }
  throw Error('navigation timeout')
}
async function open() {
  target = (await send('Target.createTarget',{url:'about:blank'})).targetId
  const {sessionId} = await send('Target.attachToTarget',{targetId:target,flatten:true})
  page = (method,params)=>send(method,params,sessionId)
  await page('Page.enable')
  await page('Runtime.enable')
  await navigate()
}
async function close() {
  assert.ok((await send('Target.closeTarget',{targetId:target})).success)
}
async function pausedIdle() {
  await delay(250)
  const start = metrics(child.pid), t = performance.now()
  await delay(1600)
  const end = metrics(child.pid)
  assert.deepEqual(start.ids,end.ids)
  const percent = 100*(end.cpuMs-start.cpuMs)/(performance.now()-t)
  assert.ok(percent>=0 && percent<3,'paused CPU '+percent.toFixed(2)+'% of one core')
  return percent.toFixed(2)+'% of one core'
}
async function suite() {
  await open()
  await test('screenshot pixel calibration',async()=>{
    await evaluate('document.body.style.background="red";true')
    colour(pixel((await page('Page.captureScreenshot',{format:'png'})).data,32,32))
  })
  await close()
  await delay(400)
  const start = metrics(child.pid)
  await open()
  for (const [file,types] of [
    ['red.webm',['video/webm','video/webm; codecs="vp8"','video/webm; codecs=vp8.0']],
    ['red.mp4',['video/mp4','video/mp4; codecs="avc1.64000A"']],
    ['sample.wav',['audio/wav','audio/wav; codecs=1','audio/x-wav','audio/wave']]
  ]) {
    await test(file+' advertised playback, pause, seek, loop and ended',async()=>{
      await navigate()
      const advertised = await run((file,types)=>{
        const probe = document.createElement(file.endsWith('.wav')?'audio':'video')
        return types.map(t=>[t,probe.canPlayType(t)])
      },file,types)
      console.log('canPlayType',advertised)
      for (const [mime,support] of advertised) assert.ok(support,'not advertised '+mime)
      const result = await run(async file=>{
        const tag = file.endsWith('.wav')?'audio':'video'
        const m = await play(file)
        if (!(m.duration>0.5 && !m.paused && m.currentTime>0)) throw Error('playback did not advance')
        m.pause()
        const at = m.currentTime
        await new Promise(r=>setTimeout(r,100))
        if (!m.paused || m.currentTime!==at) throw Error('pause drift')
        await eventAfter(m,'seeked',()=>{m.currentTime=0.25})
        if (Math.abs(m.currentTime-0.25)>0.01) throw Error('seek')
        m.loop=true
        m.currentTime=m.duration-0.08
        await m.play()
        await waitFor(()=>m.currentTime<0.3)
        if (m.ended || m.paused) throw Error('loop')
        m.loop=false
        await eventAfter(m,'ended',()=>{m.currentTime=m.duration-0.1})
        if (!m.ended || !m.paused) throw Error('end state')
        if (tag==='video') return sample(m)
        const ctx = new OfflineAudioContext(1,16000,16000)
        const decoded = await ctx.decodeAudioData(await (await fetch('/sample.wav')).arrayBuffer())
        return decoded.getChannelData(0).some(x=>Math.abs(x)>0.001)
      },file)
      if (file.endsWith('.wav')) assert.equal(result,true)
      else exactRed(result,[254,0,0])
      return result
    })
  }
  for (const name of ['marked.webm','marked.mp4']) {
    await test('explicit full-range BT.709 '+name,async()=>{
      await navigate()
      const p = await run(async file=>{const v=await play(file);v.pause();return sample(v)},name)
      exactRed(p,[255,36,10])
      return p
    })
  }
  for (const name of ['aac.mp4','libopus.webm','libvorbis.webm']) {
    await test('silent picture with unsupported audio '+name,async()=>{
      await navigate()
      const rgb = await run(async file=>{const v=await play(file); v.pause(); return sample(v)},name)
      colour(rgb)
      return rgb
    })
  }
  await test('unsupported codecs are not advertised',async()=>{
    const yes = await run(()=>['audio/mpeg','audio/mp4','video/mp4; codecs=avc1.6400ff','video/mp4; codecs="av01.0.01M.08"',
      'video/mp4; codecs="avc1.42E01E,mp4a.40.2"','video/webm; codecs=vp9',
      'video/webm; codecs="vp8,opus"','video/webm; codecs="vp8,vorbis"','audio/wav; codecs=3']
      .filter(type=>document.createElement('video').canPlayType(type)))
    assert.deepEqual(yes,[])
  })
  let mixedReady = false
  await test('two videos, independent clocks, canvas and page screenshot',async()=>{
    await navigate()
    const values = await run(async()=>{
      const [a,b] = await Promise.all([play('red.webm',true),play('blue.mp4',true)])
      a.pause()
      const at=a.currentTime, before=b.currentTime
      await waitFor(()=>b.currentTime!==before)
      if (at!==a.currentTime) throw Error('clocks coupled')
      b.pause()
      return [sample(a),sample(b)]
    })
    mixedReady = true
    colour(values[0]); colour(values[1],true)
    const shot = await page('Page.captureScreenshot',{format:'png'})
    colour(pixel(shot.data,32,32)); colour(pixel(shot.data,32,96),true)
    return values
  })
  // A failed mixed pair may leave one player running. Its failure is already
  // recorded. Use a fresh VP8 pair for an independent idle measurement then.
  await test('paused process tree idle '+(mixedReady?'VP8 + AVC':'VP8 + VP8 control'),async()=>{
    if (!mixedReady) {
      await navigate('/left')
      await navigate()
      await run(async()=>{
        const videos = await Promise.all([play('red.webm',true),play('blue.webm',true)])
        for (const v of videos) v.pause()
        return true
      })
    }
    const states = await run(()=>players.map(v=>({
      paused:v.paused,ready:v.readyState,time:v.currentTime,error:v.error?.code,width:v.videoWidth
    })))
    assert.ok(states.length===2 && states.every(v=>v.paused && v.ready>=2 && v.time>0 && !v.error && v.width>0),
      'CPU not sampled, player state '+JSON.stringify(states))
    return pausedIdle()
  })
  await test('1080p display crop and canvas',async()=>{
    await navigate()
    const [w,h,p] = await run(async()=>{const v=await play('hd.mp4');v.pause();return [v.videoWidth,v.videoHeight,sample(v)]})
    assert.deepEqual([w,h],[1920,1080]);exactRed(p,[255,24,0])
    return [w,h,p]
  })
  for (const ext of ['webm','mp4','wav']) for (const kind of ['bad','cut']) {
    await test(kind+'.'+ext+' rejects play with a media error',async()=>{
      await navigate()
      const code = await run(async name=>{
        try { await play(name);return 0 } catch { return players[0].paused && players[0].error?.code }
      },kind+'.'+ext)
      assert.ok(code===3 || code===4,'unexpected error code '+code)
    })
  }
  await test('navigation during active playback',async()=>{
    await navigate()
    assert.equal(await run(async()=>!(await play('red.mp4',true)).paused),true)
    await navigate('/left')
    assert.equal(await evaluate('document.title'), 'left')
  })
  await test('close a playing tab and return near warm private bytes',async()=>{
    await navigate()
    assert.equal(await run(async()=>!(await play('hd.mp4',true)).paused),true)
    await close()
    const limit = 24*1024*1024
    let delta
    for (let i=0;i<4;i++) {
      await delay(450)
      delta = metrics(child.pid).bytes-start.bytes
      if (delta<=limit) break
    }
    assert.ok(child.exitCode===null, 'browser exited')
    assert.ok(delta<=limit,'retained '+delta+' bytes over warm baseline')
    return delta+' bytes over warm baseline'
  })
}
try {
  const hash = createHash('sha256')
  for await (const chunk of fs.createReadStream(exe)) hash.update(chunk)
  console.log('Executable',path.basename(exe),'SHA-256',hash.digest('hex'))
  fixtures()
  await new Promise((ok,fail)=>server.once('error',fail).listen(0,'127.0.0.1',ok))
  child = spawn(exe,['--headless=new','--no-first-run','--disable-background-networking',
    '--remote-debugging-pipe','--wait-for-navigation','--window-size=640,360',
    '--user-data-dir='+path.join(root,'data')],{...opts,stdio:['ignore','ignore','pipe','pipe','pipe']})
  child.stderr.resume()
  send = pipe(child)
  console.log((await send('Browser.getVersion')).product)
  await suite()
  if (failures) process.exitCode=1
} finally {
  if (child?.pid && child.exitCode===null) {
    const exited = new Promise(ok=>child.once('exit',ok))
    send('Browser.close').catch(()=>{})
    await Promise.race([exited,delay(1800)])
    if (child.exitCode===null) { child.kill(); await Promise.race([exited,delay(1500)]) }
  }
  server.closeAllConnections()
  server.close()
  if (path.dirname(root)===path.resolve(os.tmpdir()) && path.basename(root).startsWith('media-test-') && !fs.lstatSync(root).isSymbolicLink()) {
    fs.rmSync(root,{recursive:true,maxRetries:4,retryDelay:100})
  }
}
