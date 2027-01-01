// node tests/pdf/viewer.mjs EXE [--script]   The latter tests only the JS on an older build.
import { spawn } from 'node:child_process'
import { readFileSync, mkdtempSync, mkdirSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { createServer } from 'node:http'
import { once } from 'node:events'
import { setTimeout as wait } from 'node:timers/promises'
import assert from 'node:assert/strict'
import { readPng } from '../raster/png.mjs'
import { files, asset, links } from './fixtures.mjs'

const script = process.argv[3] === '--script'
const exe = resolve(process.argv[2])
const hits = []
let referrer
let wrapper
const decoders = ['jbig2','openjpeg'].map(name=>'/wasm/'+name+'_nowasm_fallback.js')
if (script) {
  const body = readFileSync(new URL('../../pkg/engine/web/pdf_viewer.blood',import.meta.url),'utf8')
  const main = body.split('r#"')[1].split('"#')[0]
  wrapper = ['pdf','pdf.worker'].map(n=>asset('build/'+n+'.min.mjs')).join('\n') +
    `\nfunction load(name) {
      if (!name.startsWith('wasm/')) return null
      return new Promise((resolve,reject)=>{
        const s=document.createElement('script')
        s.src='/'+name
        s.onload=()=>resolve(s.decoder)
        s.onerror=reject
        document.head.append(s)
      })
    }` +
    '\nfetch("/bytes/"+location.pathname.slice(1)).then(r=>r.arrayBuffer()).then(b=>(' + main +
    ')(new Uint8Array(b),load,805306368)).catch(e=>document.title=String(e))'
}
function serve(q,r) {
  const name = q.url
  hits.push(name)
  if (script && decoders.includes(name)) {
    const src=asset(name.slice(1)).toString().replace('"use strict";','"use strict";document.currentScript.decoder=')
    return r.writeHead(200,{'content-type':'text/javascript'}).end(src)
  }
  if (name === '/viewer.js' && script) return r.writeHead(200,{'content-type':'text/javascript'}).end(wrapper)
  if (name === '/redirect') return r.writeHead(302,{location:'/sample.pdf'}).end()
  const html = text=>r.writeHead(200,{'content-type':'text/html'}).end('<!doctype html><body style="margin:0">'+text)
  if (name === '/embed') return html('<embed src="/sample.pdf" type="'+(script?'text/html':'application/pdf')+'" width="1280" height="720">')
  if (name === '/iframe') return html('<iframe id="f" src="/redirect" style="border:none;width:1280px;height:720px"></iframe>')
  if (name === '/same') return html(`<iframe id="f" src="/slow.pdf" width="960" height="650"></iframe>
    <script>
      const frame=document.getElementById('f'), initial=frame.contentDocument, win=frame.contentWindow
      if (initial) { win.marker=17; initial.body.textContent='blank' }
      window.early=!!initial && initial.URL==='about:blank' && win.marker===17 && win.document===initial
    </script>`)
  if (name === '/slow.pdf') return setTimeout(()=>r.writeHead(200,{'content-type':'application/pdf'}).end(files.get('/text.pdf')),250)
  if (name === '/two') return html('<iframe width="600" height="600" src="/sample.pdf"></iframe><iframe width="600" height="600" src="'+(script?base:other)+'/text.pdf"></iframe>')
  if (name === '/clicked') {
    referrer = q.headers.referer || ''
    return html('<title>clicked</title>')
  }
  if (name === '/away') return html('<title>safe</title>Done')
  const file = name.replace(/^\/bytes\//,'/')
  if (files.has(file)) {
    if (script && file===name) {
      r.setHeader('Content-Security-Policy',"default-src 'none'; script-src 'self'; style-src 'unsafe-inline'; connect-src 'self'")
      return html('<script src="/viewer.js"></script>')
    }
    return r.writeHead(200,{'content-type':'application/pdf'}).end(files.get(file))
  }
  r.writeHead(404).end()
}
const servers = [createServer(serve),createServer(serve)]
for (const s of servers) await new Promise(r=>s.listen(0,'127.0.0.1',r))
const [base, other] = servers.map(s=>'http://127.0.0.1:'+s.address().port)
links(base)
const home = mkdtempSync(join(tmpdir(),'pdf-test-'))
const env = Object.fromEntries(Object.entries(process.env).filter(([k])=>/^(SystemRoot|windir|Path|ProgramFiles.*|ComSpec|SystemDrive|PATHEXT|NUMBER_OF_PROCESSORS|PROCESSOR_ARCHITECTURE|OS|ProgramData|PUBLIC)$/i.test(k)))
Object.assign(env,{HOME:home,TEMP:home,TMP:home,USERPROFILE:home,APPDATA:join(home,'roaming'),LOCALAPPDATA:join(home,'local'),BLOOD_TRANSFER_ROOT:join(home,'transfer')})
for (const p of [env.APPDATA,env.LOCALAPPDATA,env.BLOOD_TRANSFER_ROOT]) mkdirSync(p)
const child = spawn(exe,['--headless','--enable-back-forward-cache','--no-first-run','--disable-background-networking','--remote-debugging-pipe','--wait-for-navigation','--window-size=1280,720','--user-data-dir='+join(home,'data')],{cwd:home,env,windowsHide:true,stdio:['ignore','ignore','pipe','pipe','pipe']})
const exit = once(child,'exit')
const alarm = setTimeout(()=>{ child.kill(); process.exit(2) },50000)
let buf = Buffer.alloc(0), id = 0, session, err = ''
child.stderr.on('data',b=>{ if (err.length<1024) err+=b })
child.stdio[3].on('error',()=>{})
const calls = new Map()
child.stdio[4].on('data',chunk=>{
  buf=Buffer.concat([buf,chunk])
  for (let n;(n=buf.indexOf(0))>=0;) {
    const m=JSON.parse(buf.subarray(0,n))
    buf=buf.subarray(n+1)
    if (m.id) { calls.get(m.id)?.(m); calls.delete(m.id) }
    if (m.method==='Runtime.exceptionThrown') console.error(JSON.stringify(m.params).slice(0,350))
  }
})
function send(method,params={},sessionId=session) {
  return new Promise((resolve,reject)=>{
    const n=++id
    const timer=setTimeout(()=>{ calls.delete(n);reject(Error(method+' timeout')) },5500)
    calls.set(n,m=>{ clearTimeout(timer);m.error?reject(Error(method+' '+m.error.message)):resolve(m.result) })
    child.stdio[3].write(JSON.stringify({id:n,method,params,sessionId})+'\0')
  })
}
async function ev(expression) {
  const a=await send('Runtime.evaluate',{expression,returnByValue:true,awaitPromise:true})
  if (a.exceptionDetails) throw Error(JSON.stringify(a.exceptionDetails).slice(0,400))
  return a.result.value
}
async function go(path) {
  await send('Page.navigate',{url:base+path})
  await wait(250)
}
async function pixels() {
  const {w,h,px}=readPng(Buffer.from((await send('Page.captureScreenshot',{format:'png'})).data,'base64'))
  let green=0,purple=0,red=0,blue=0,black=0
  for (let y=100;y<h;y+=10) for(let x=80;x<w;x+=10){
    const i=(y*w+x)*4,r=px[i],g=px[i+1],b=px[i+2]
    if(r<25&&g>175&&b>25&&b<80)green++
    if(r>180&&g<25&&b>180)purple++
    if(r>240&&g<50&&b<50)red++
    if(r<45&&g<100&&b>200)blue++
    if(r<32&&g<32&&b<32)black++
  }
  return {green,purple,red,blue,black}
}
try {
  const {targetId}=await send('Target.createTarget',{url:'about:blank'})
  session=(await send('Target.attachToTarget',{targetId,flatten:true})).sessionId
  await send('Page.enable')
  await send('Runtime.enable')
  for(const path of ['/embed','/iframe','/sample.pdf','/blank.pdf','/text.pdf','/image.pdf','/appearances.pdf','/jpx.pdf','/jbig2.pdf','/scan.pdf#zoom=100','/twenty.pdf#page=20&zoom=100','/two']) {
    if (path==='/two'&&!script) {
      await go('/away')
      await send('Blood.allowLocalAddress',{origin:base,host:'127.0.0.1',port:servers[1].address().port})
    }
    await go(path)
    await wait(1000)
    const c=await pixels()
    const title=await ev('document.title')
    console.log(path,title,c)
    if(path==='/blank.pdf') {assert.equal(c.green+c.purple,0);assert.equal(await ev('document.querySelectorAll("canvas").length'),1)}
    else if(path==='/text.pdf') {
      assert.equal(title,'text.pdf')
      assert.match(await ev('document.body.textContent'),/Reading PDF/)
      assert.match(JSON.stringify(await send('Accessibility.getFullAXTree')),/Reading PDF/)
      assert(await ev('window.find("Reading PDF")'))
      assert.match(await ev('getSelection().selectAllChildren(document.body);getSelection().toString()'),/Reading PDF/)
      assert(c.black>0)
    } else if(path==='/image.pdf') assert(c.red>50&&c.blue>50)
    else if(path==='/appearances.pdf') {
      assert(c.red>100 && c.blue>100)
      assert.equal(await ev('document.querySelectorAll("form,input,textarea,select,button").length'),0)
      assert(!hits.some(n=>decoders.includes(n)))
    } else if(path==='/jpx.pdf') {
      assert(c.red>500)
      assert.deepEqual(hits.filter(n=>decoders.includes(n)),script?[decoders[1]]:[])
    } else if(path==='/jbig2.pdf') {
      assert(c.black>500)
      assert.deepEqual(hits.filter(n=>decoders.includes(n)),script?[decoders[1],decoders[0]]:[])
    } else if(path.startsWith('/scan.pdf')) {
      assert(c.black>350 && c.black<700)
      assert(await ev('Array.from(document.querySelectorAll("canvas")).every(c=>c.width*c.height<=8000000)'))
    } else if(path.startsWith('/twenty')) {
      assert(c.blue>500)
      assert(await ev(`!!document.querySelector('[data-page="20"] canvas')`))
      await ev('window.scrollTo(0,0)')
      await wait(600)
      assert(await ev('document.querySelectorAll("canvas").length<=4 && !document.querySelector(\'[data-page="20"] canvas\') && !!document.querySelector(\'[data-page="1"] canvas\')'))
      await ev('location.hash="zoom=800&page=1";void 0')
      await wait(650)
      assert(await ev('Array.from(document.querySelectorAll("canvas")).some(c=>c.width>2500 && c.width*c.height<=8000000)'))
    } else {
      assert(c.green>50&&c.purple>50)
      if (path==='/two') assert(c.black>0)
      if (path==='/sample.pdf'&&!script) {
        assert.equal(await ev('origin'),'null')
        assert.equal(await ev('fetch("/blocked").then(()=>false,()=>true)'),true)
        assert.equal(await ev('window.open("/blocked")===null'),true)
      }
      if ((path==='/iframe'||path==='/two')&&!script) {
        assert(await ev('Array.from(document.querySelectorAll("iframe")).every(f=>{try{return !f.contentDocument&&!f.contentWindow.document}catch(e){return !f.contentDocument}})'))
        const children=(await send('Page.getFrameTree')).frameTree.childFrames
        assert.equal(children.length,path==='/two'?2:1)
        for (const {frame} of children) {
          const world=await send('Page.createIsolatedWorld',{frameId:frame.id,worldName:'pdf-test'})
          const a=await send('Runtime.evaluate',{contextId:world.executionContextId,returnByValue:true,
            expression:'(()=>{try{void parent.document;return false}catch(e){return origin==="null" && !!document.querySelector("canvas")}})()'})
          assert.equal(a.result.value,true)
        }
        assert.equal(await ev('fetch("/sample.pdf").then(r=>r.text()).then(t=>t.slice(0,5))'),'%PDF-')
      }
    }
  }
  if (!script) {
    await go('/same')
    await wait(1300)
    assert((await pixels()).black>0)
    assert.equal(await ev('window.early'),true)
    assert.equal(await ev('frame.contentDocument===null && frame.contentWindow===win'),true)
    assert.equal(await ev('(()=>{try{void win.document;return false}catch(e){return true}})()'),true)
    const [child]=(await send('Page.getFrameTree')).frameTree.childFrames
    const world=await send('Page.createIsolatedWorld',{frameId:child.frame.id,worldName:'pdf-test'})
    const a=await send('Runtime.evaluate',{contextId:world.executionContextId,returnByValue:true,
      expression:'origin==="null" && !("marker" in window) && document.body.textContent.includes("Reading PDF")'})
    assert.equal(a.result.value,true)
  }
  await go('/links.pdf#zoom=100')
  await wait(650)
  const hrefs=await ev('Array.from(document.links,a=>a.href)')
  assert.deepEqual(hrefs,[base+'/clicked','https://example.invalid/'])
  await ev('window.restored=false;addEventListener("pageshow",e=>window.restored=e.persisted);void 0')
  const point=await ev('(()=>{const a=document.querySelector("a");a.click();const r=a.getBoundingClientRect();return {x:r.left+5,y:r.top+5}})()')
  await wait(200)
  assert(!hits.includes('/clicked'))
  for (const type of ['mousePressed','mouseReleased']) {
    await send('Input.dispatchMouseEvent',{type,...point,button:'left',clickCount:1})
  }
  await wait(600)
  assert.equal(await ev('document.title'),'clicked')
  assert.equal(referrer,'')
  await ev('history.back();void 0')
  await wait(1000)
  assert.equal(await ev('window.restored'),true)
  assert(await ev('!!document.querySelector("canvas")'))
  await go('/twenty.pdf')
  await go('/away')
  assert.equal(await ev('document.title+document.querySelectorAll("canvas").length'),'safe0')
  assert(!hits.includes('/blocked'))
  console.log('PASS',script?'page-script rendering only':'native viewer')
} catch(e) {
  console.error(e.message,err,hits.slice(-12))
  process.exitCode=1
} finally {
  for(const s of servers) {s.close();s.closeAllConnections()}
  if(child.exitCode===null) {
    session=undefined
    void send('Browser.close').catch(()=>{})
    await Promise.race([exit,wait(1700)])
    if(child.exitCode===null) {child.kill();await exit}
  }
  clearTimeout(alarm)
  rmSync(home,{recursive:true,force:true,maxRetries:3})
}
