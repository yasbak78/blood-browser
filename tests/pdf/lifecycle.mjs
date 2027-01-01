// Deterministic viewer tests. Hold render promises open until eviction or pagehide.
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { runInNewContext } from 'node:vm'
import { setImmediate as turn } from 'node:timers/promises'

const src = readFileSync(new URL('../../pkg/engine/web/pdf_viewer.blood',import.meta.url),'utf8').split('r#"')[1].split('"#')[0]
async function trial(count) {
  const events = {}, canvases = new Map(), cancelled = [], requested = []
  let destroyed = false, root
  const element = tag => ({
    style:{}, setAttribute(){}, insertBefore(){}, remove(){}, getContext(){return {}},
    append(el){ if (tag==='body') root=el }
  })
  const pdf = {
    numPages:count,
    async getPage(i) {
      requested.push(i)
      return {
        getViewport:({scale})=>({width:500*scale,height:400*scale}),
        render({annotationMode}){
          assert.equal(annotationMode,1)
          const c = created.at(-1)
          canvases.set(i,c)
          return {promise:new Promise(()=>{}),cancel(){ cancelled.push(i) }}
        },
        cleanup(){}
      }
    }
  }
  const created=[]
  const ctx = {
    location:{pathname:'/demo.pdf',hash:'#page=2500&zoom=800'}, URLSearchParams,
    document:{
      body:element('body'),head:element('head'),
      createElement(tag){const el=element(tag);if(tag==='canvas')created.push(el);return el}
    },
    innerWidth:1280,innerHeight:720,scrollY:0,scrollX:0,devicePixelRatio:2,
    scrollTo(x,y){ctx.scrollY=y}, addEventListener(name,fn){events[name]=fn},
    requestAnimationFrame(fn){fn()},
    pdfjsWorker:{},
    pdfjsLib:{AnnotationMode:{DISABLE:0,ENABLE:1},getDocument(options){
      assert(options.maxImageSize>=4960*7016)
      assert.equal(options.useWasm,false)
      assert.equal(options.isEvalSupported,false)
      return {promise:Promise.resolve(pdf),destroy(){destroyed=true}}
    }}
  }
  runInNewContext(src,ctx)(new Uint8Array(),()=>null,768*1024*1024)
  await turn()
  if (count>5000) {
    assert.equal(destroyed,true)
    assert.equal(requested.length,0)
    assert.match(root.textContent,/Unable/)
    return
  }
  assert.deepEqual([...canvases.keys()],[2500,2499,2501])
  for(const c of canvases.values()) assert(c.width*c.height<=8000000 && c.width>2500)
  events.pagehide({persisted:true})
  assert(!destroyed)
  events.pageshow({persisted:true})
  ctx.scrollY=0
  events.scroll()
  await turn()
  assert.deepEqual(cancelled,[2500,2499,2501])
  assert.equal(canvases.get(2500).width,0)
  assert.equal(canvases.size,5)
  events.pagehide({persisted:false})
  assert(destroyed)
  assert.equal(cancelled.length,5)
  assert.equal(canvases.get(1).width,0)
}
await trial(5000)
await trial(5001)
console.log('PASS PDF page limit, 8 MP downscaling, neighbor eviction, history and cancellation')
