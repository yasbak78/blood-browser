import { readFileSync } from 'node:fs'
import * as z from 'node:zlib'

const packed = readFileSync(new URL('../../pkg/engine/web/pdf_assets.blood', import.meta.url),'utf8')
export function asset(name) {
  const marker = '"' + name + '" => "'
  const start = packed.indexOf(marker)
  if (start < 0) throw Error(name)
  const i = start + marker.length
  return z.inflateSync(Buffer.from(packed.slice(i,packed.indexOf('"',i)),'base64'))
}
export const files = new Map()
for (const name of ['blank','sample']) files.set('/'+name+'.pdf',Buffer.from(benchmark(name==='blank')))
function benchmark(blank){
 const ops=blank?'1 1 1 rg 0 0 500 400 re f':'0 0.8 0.2 rg 0 0 250 400 re f\n0.8 0 0.8 rg 250 0 250 400 re f'
 const objects=['<< /Type /Catalog /Pages 2 0 R >>','<< /Type /Pages /Kids [3 0 R] /Count 1 >>','<< /Type /Page /Parent 2 0 R /MediaBox [0 0 500 400] /Resources <<>> /Contents 4 0 R >>','<< /Length '+ops.length+' >>\nstream\n'+ops+'\nendstream']
 let s='%PDF-1.4\n',table='xref\n0 5\n0000000000 65535 f \n'
 objects.forEach((o,i)=>{table+=String(s.length).padStart(10,'0')+' 00000 n \n';s+=i+1+' 0 obj\n'+o+'\nendobj\n'})
 return s+table+'trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n'+s.length+'\n%%EOF\n'
}

const zip=(props,data)=>{const b=z.deflateSync(data);return "<< "+props+" /Filter /FlateDecode /Length "+b.length+" >>\nstream\n"+b.toString("latin1")+"\nendstream"}
function pdf(name,ops,resources="",other=[],fields=""){
 const rows=["<< /Type /Catalog /Pages 2 0 R >>","<< /Type /Pages /Count "+ops.length+" /Kids ["+ops.map((_,i)=> (3+i*2)+" 0 R").join(" ")+"] >>"]
 for(const x of ops)rows.push("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 500 400] "+fields+" /Resources << "+resources+" >> /Contents "+(rows.length+2)+" 0 R >>",zip("",Buffer.from(x)))
 rows.push(...other)
 let s="%PDF-1.7\n%\xCA\xFE\xDE\xAD\n",xref="xref\n0 "+(rows.length+1)+"\n0000000000 65535 f \n"
 rows.forEach((x,i)=>{xref+=String(s.length).padStart(10,"0")+" 00000 n \n";s+=(i+1)+" 0 obj\n"+x+"\nendobj\n"})
 files.set("/"+name+".pdf",Buffer.from(s+xref+"trailer\n<< /Root 1 0 R /Size "+(rows.length+1)+" >>\nstartxref\n"+s.length+"\n%%EOF\n","latin1"))
}
const t=asset("standard_fonts/LiberationSans-Regular.ttf")
const tab={};for(let i=12;i<12+16*t.readUInt16BE(4);i+=16)tab[t.toString("ascii",i,i+4)]=t.readUInt32BE(i+8)
const w=Array.from({length:95},(_,i)=>Math.round(1000*t.readUInt16BE(tab.hmtx+4*(3+i))/t.readUInt16BE(tab.head+18)))

pdf("text",["BT /F1 52 Tf 32 248 Td (Reading PDF) Tj 0 -85 Td /F1 33 Tf (Aa Bb 12345 xyz) Tj ET"],"/Font << /F1 5 0 R >>",["<< /Type /Font /Subtype /TrueType /BaseFont /LiberationSans /FirstChar 32 /LastChar 126 /Widths ["+w.join(" ")+"] /Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>","<< /Type /FontDescriptor /FontName /LiberationSans /Flags 32 /FontBBox [-544 -303 1302 980] /ItalicAngle 0 /Ascent 905 /Descent -212 /CapHeight 688 /StemV 80 /FontFile2 7 0 R >>",zip("/Length1 "+t.length,t)])
const buf=Buffer.alloc(200*160*3)
for(let i=0;i<32000;i++)buf.set([[255,32,32],[32,64,255],[255,192,0],[0,160,160]][+(i%200>=100)+2*(i>=16000)],i*3)
pdf("image",["q 400 0 0 320 50 40 cm /Im Do Q"],"/XObject << /Im 5 0 R >>",[zip("/Type /XObject /Subtype /Image /Width 200 /Height 160 /BitsPerComponent 8 /ColorSpace /DeviceRGB",buf)])
// A4 at 600 dpi, 34,799,360 source pixels. The upper half is black.
const scan=Buffer.alloc(620*7016)
scan.fill(255,620*3508)
const paint=['q 500 0 0 400 0 0 cm /Im Do Q'], resource='/XObject << /Im 5 0 R >>'
pdf('scan',paint,resource,[zip('/Type /XObject /Subtype /Image /Width 4960 /Height 7016 /BitsPerComponent 1 /ColorSpace /DeviceGray',scan)])
function codedImage(name,filter,format,bytes) {
  pdf(name,paint,resource,['<< /Type /XObject /Subtype /Image /Width 16 /Height 16 '+format+
    ' /Filter /'+filter+' /Length '+bytes.length+' >>\nstream\n'+bytes.toString('latin1')+'\nendstream'])
}
// A solid red RGB tile encoded with FFmpeg's jpeg2000 encoder in raw J2K format.
codedImage('jpx','JPXDecode','/BitsPerComponent 8 /ColorSpace /DeviceRGB',Buffer.from(
  '/0//UQAvAAAAAAAQAAAAEAAAAAAAAAAAAAABAAAAAQAAAAAAAAAAAAADBwEBBwEBBwEB/1IADAAAAAEABgICAAD/XAApIn8gfuB+4H6gdvB28HbAbwBvAG7gZ1BnUGdoUAVQBVBHV9NX01di/2QAEAABTGF2YzYzLjEuMTAy/5AACgAAAAAANQAB/5Pf+DAYBJpf3/gwGAc4h9/4MBgHOIcAAAAAAAAAAAAAAAAAAAAAAAD/2Q==','base64'))
// Embedded JBIG2 PageInformation with a black default pixel, then EndOfPage.
codedImage('jbig2','JBIG2Decode','/BitsPerComponent 1 /ColorSpace /DeviceGray',Buffer.from(
  '0000000130000100000013'+'00000010000000100000000000000000040000'+'0000000231000100000000','hex'))
const appearance=color=>zip('/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources <<>>',
  Buffer.from(color+' rg 0 0 100 100 re f'))
pdf('appearances',['q Q'],'',[
  '<< /Type /Annot /Subtype /Stamp /Rect [30 200 130 300] /AP << /N 7 0 R >> >>',
  '<< /Type /Annot /Subtype /Widget /FT /Tx /T (field) /V (value) /Rect [210 200 310 300] /AP << /N 8 0 R >> >>',
  appearance('1 0 0'),appearance('0 0 1')
],'/Annots [5 0 R 6 0 R]')
export function links(origin) {
  const annots = [origin+'/clicked','https://example.invalid/','file:///no','javascript:alert','mailto:invalid']
    .map((url,i)=>'<< /Type /Annot /Subtype /Link /Rect [20 '+(340-50*i)+' 180 '+(375-50*i)+'] /A << /S /URI /URI ('+url+') >> >>')
  pdf('links',['0 0 1 rg 20 340 160 35 re f'],'',annots,'/Annots [5 0 R 6 0 R 7 0 R 8 0 R 9 0 R]')
}
pdf("twenty",Array.from({length:20},(_,i)=>"0.1 0.3 0.9 rg 20 50 "+(20*(i+1))+" 300 re f"))
