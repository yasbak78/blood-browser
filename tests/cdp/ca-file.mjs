// A certificate authority given with --ca-file is trusted, by pages, sub-requests and through a proxy that
// ends TLS itself. Everything else that is wrong with a certificate is still refused.
import assert from 'node:assert/strict';
import {execFile} from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import http from 'node:http';
import https from 'node:https';
import net from 'node:net';
import {chromium} from 'playwright-core';
import {certs} from '../lab/certs.mjs';
import {serve} from '../lab/server.mjs';
const exe=process.argv[2];
const {caFile,server:labCerts}=certs();
const site=await serve({tls:true});
const at=kind=>`https://localhost:${site.tls[kind]}/`;
// As an intercepting proxy does: whatever the host asked for, answer with a certificate of the lab's.
const proxy=http.createServer();
proxy.on('connect',(req,socket)=>{const to=net.connect(site.tls.good,'127.0.0.1',()=>{socket.write('HTTP/1.1 200 OK\r\n\r\n');to.pipe(socket);socket.pipe(to)});to.on('error',()=>socket.destroy());socket.on('error',()=>to.destroy())});
await new Promise(ok=>proxy.listen(0,'127.0.0.1',ok));
// TLS is to the proxy itself here, unlike CONNECT above. It must use the same extra CA.
const tlsProxy=https.createServer(labCerts.good);
tlsProxy.on('connect',(req,socket)=>{const to=net.connect(site.tls.good,'127.0.0.1',()=>{socket.write('HTTP/1.1 200 OK\r\n\r\n');to.pipe(socket);socket.pipe(to)});to.on('error',()=>socket.destroy());socket.on('error',()=>to.destroy())});
await new Promise(ok=>tlsProxy.listen(0,'127.0.0.1',ok));
// The server runs in this process, so nothing here may block it.
const run=(...args)=>new Promise(ok=>execFile(exe,args,{timeout:20000},(e,out,err)=>ok({status:e?e.code:0,out,err})));
const open=args=>chromium.launch({executablePath:exe,args});
try {
  let browser=await open([]);
  await assert.rejects((await browser.newPage()).goto(at('good')),/net::ERR_CERT/);
  await browser.close();
  browser=await open([`--ca-file=${caFile}`]);
  try {
    const page=await browser.newPage();
    await page.goto(at('good'));
    assert.equal(await page.evaluate(u=>fetch(u).then(r=>r.ok),at('good')+'?again'),true);
    for(const kind of ['untrusted','expired','wronghost','selfsigned'])
      await assert.rejects(page.goto(at(kind)),/net::ERR_CERT/,kind);
    const context=await browser.newContext({proxy:{server:`http://127.0.0.1:${proxy.address().port}`,bypass:'<-loopback>'}});
    await (await context.newPage()).goto(at('good')+'?proxied');
    const tlsContext=await browser.newContext({proxy:{server:`https://127.0.0.1:${tlsProxy.address().port}`,bypass:'<-loopback>'}});
    await (await tlsContext.newPage()).goto(at('good')+'?tls-proxied');
  } finally { await browser.close(); }
  const read=await run('html',at('good'),'--ca-file',caFile);
  assert.equal(read.status,0,read.err);
  assert.match(read.out,/<html/i);
  assert.equal((await run('html',at('good'))).status,4);
  const tmp=fs.mkdtempSync(path.join(os.tmpdir(),'ca-file-'));
  try {
    const file=path.join(tmp,'page.pdf');
    const pdf=await run('--headless','--ca-file',caFile,'--print-to-pdf='+file,at('good'));
    assert.equal(pdf.status,0,pdf.err);
    assert.equal(fs.readFileSync(file).subarray(0,5).toString(),'%PDF-');
    assert.equal((await run('--print-to-pdf='+file,'--ca-file='+caFile+'.missing',at('good'))).status,2);
  } finally { fs.rmSync(tmp,{recursive:true,force:true}); }
  const tlsProxyUrl=`https://127.0.0.1:${tlsProxy.address().port}`;
  assert.equal((await run('html',at('good'),'--proxy',tlsProxyUrl)).status,4);
  const proxied=await run('html',at('good'),'--proxy',tlsProxyUrl,'--ca-file',caFile);
  assert.equal(proxied.status,0,proxied.err);
  assert.match(proxied.out,/<html/i);
  for(const wrong of [caFile+'.none',exe]) assert.equal((await run('serve','--cdp','--port=0','--ca-file',wrong)).status,2);
  console.log('certificate authority from a file: pages, fetch, proxy, PDF and command line passed');
} finally { proxy.close(); tlsProxy.close(); await site.close(); }
