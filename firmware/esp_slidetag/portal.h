// Portal page served by the ESP32. The browser does the image work:
// crop to 240x240, tone-adjust, convert to CIE Lab, quantize to the
// panel's 6 inks by Lab distance (Atkinson error diffusion in Detail
// mode, ordered Bayer on lightness in Compact), auto-fit under the
// tag's measured 29,064 B slot limit, RLE-encode to XTEK, then POST
// the result to /upload. The ESP32 never decodes images.
#pragma once
const char PORTAL_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>esp-slidetag</title>
<style>
 body{font-family:system-ui,sans-serif;margin:16px;max-width:440px}
 h1{font-size:19px;display:inline-block;margin:0 8px 0 0}
 #pill{font-size:13px;color:#444}
 #bar{margin:8px 0;padding:6px 8px;border:1px solid #ccc;color:#444;font-size:12.5px;font-family:ui-monospace,monospace}
 canvas{border:1px solid #999;image-rendering:pixelated;width:240px;height:240px;display:block;margin:12px 0;cursor:pointer}
 button{font-size:15px;padding:6px 14px;margin-right:8px}
 .sub{color:#666;font-size:13px;margin:8px 0;min-height:1.2em}
 .srow{display:flex;align-items:center;gap:8px;margin:5px 0}
 .srow label{width:84px;font-size:13px;color:#444}
 .srow input{flex:1}
 .srow span{width:36px;font-size:12px;color:#666;text-align:right}
 #log{white-space:pre-wrap;border:1px solid #ccc;padding:8px;height:200px;overflow-y:auto;font-family:monospace;font-size:12px;margin-top:12px}
</style></head><body>
<h1>esp-slidetag</h1><span id="pill">No photo</span>
<div id="bar">…</div>
<canvas id="cv" width="240" height="240" title="Tap to pick a photo"></canvas>
<input type="file" id="file" accept="image/*" hidden>
<div><label>Mode: <select id="mode">
 <option value="detail" selected>Detail — dithered, keeps detail</option>
 <option value="compact">Compact — ordered dither, smaller file</option>
</select></label></div>
<div class="srow"><label>Brightness</label><input type="range" id="sBright" min="0.7" max="1.3" step="0.01" value="1"><span id="vBright">1.00</span></div>
<div class="srow"><label>Contrast</label><input type="range" id="sContrast" min="0.7" max="1.3" step="0.01" value="1.05"><span id="vContrast">1.05</span></div>
<div class="srow"><label>Sharpness</label><input type="range" id="sSharp" min="0" max="2" step="0.05" value="1"><span id="vSharp">1.00</span></div>
<div class="srow"><label>Saturation</label><input type="range" id="sSat" min="0" max="1.5" step="0.01" value="0.9"><span id="vSat">0.90</span></div>
<div class="sub" id="meta">Tap the square to pick a photo.</div>
<div>
 <button id="upload" disabled>Upload</button>
 <button id="send">Send to tag</button>
</div>
<div class="sub">Send uses the last uploaded picture — then press the tag's button.</div>
<div id="log"></div>
<div style="margin-top:10px"><button id="test">Debug: send test pattern</button>
<a href="/wifi" style="font-size:13px">Wi-Fi settings</a></div>
<div id="status" class="sub" style="display:none">…</div>
<script>
const PANEL=[[35,25,40],[210,218,220],[230,220,20],[170,60,40],[70,80,160],[60,130,80]];
const CODES=[0,1,2,3,5,6];
const SIZE=240, BUDGET=28800, LIMIT=29064; // measured limit: 24 pages x 1211 B (29,006 B saved / 29,096 B refused, Dec 22 2026); BUDGET keeps a safety margin
let xtek=null, sending=false;
const cv=document.getElementById('cv'), ctx=cv.getContext('2d');
const meta=document.getElementById('meta'), pill=document.getElementById('pill');
const up=document.getElementById('upload'), sendBtn=document.getElementById('send'), fileEl=document.getElementById('file');
function setPill(text,cls){ pill.textContent=text; pill.className=cls||''; }
function rgb2lab(r,g,b){
 r/=255; g/=255; b/=255;
 r=r<=0.04045?r/12.92:Math.pow((r+0.055)/1.055,2.4);
 g=g<=0.04045?g/12.92:Math.pow((g+0.055)/1.055,2.4);
 b=b<=0.04045?b/12.92:Math.pow((b+0.055)/1.055,2.4);
 let x=(0.4124*r+0.3576*g+0.1805*b)/0.95047, y=0.2126*r+0.7152*g+0.0722*b, z=(0.0193*r+0.1192*g+0.9505*b)/1.08883;
 const f=t=>t>0.008856?Math.cbrt(t):7.787*t+16/116;
 x=f(x); y=f(y); z=f(z);
 return [116*y-16, 500*(x-y), 200*(y-z)];
}
const PAL_LAB=PANEL.map(p=>rgb2lab(p[0],p[1],p[2]));
function nearestLab(L,a,b){let best=0,bd=1e18;for(let i=0;i<6;i++){const p=PAL_LAB[i];const d=(L-p[0])**2+(a-p[1])**2+(b-p[2])**2;if(d<bd){bd=d;best=i;}}return best;}
function rle(bytes){const out=[];for(let i=0;i<bytes.length;){let j=i;while(j<bytes.length&&bytes[j]===bytes[i]&&j-i<255)j++;out.push(j-i,bytes[i]);i=j;}return out;}
function u32(n){return[(n>>>24)&255,(n>>>16)&255,(n>>>8)&255,n&255];}
function encode(idx){
 const n=idx.length/2, nib=new Uint8Array(n);
 for(let i=0;i<n;i++) nib[i]=(CODES[idx[2*i]]<<4)|CODES[idx[2*i+1]];
 const half=n>>1;
 const body=[...rle(nib.subarray(0,half)),...rle(nib.subarray(half))];
 const head=[0x58,0x54,0x45,0x4b,0,0,0,0,0,0,0,0,1,0,0,0,0];
 const img=[0,0,0,0,0,0,0,0,...u32(SIZE),...u32(SIZE),1,...u32(body.length)];
 const total=head.length+img.length+body.length;
 const data=new Uint8Array(Math.max(4096,total));
 data.set(head); data.set(img,head.length); data.set(body,head.length+img.length);
 data.set(u32(total),8); data.set(u32(head.length),13);
 let s=0; for(let i=12;i<total;i++) s=(s+data[i])>>>0;
 data.set(u32(s),4);
 return data;
}
function slider(id){ return parseFloat(document.getElementById(id).value); }
function sharpenBuf(buf,amt){ // luminance-only unsharp, in place
 const Y=new Float32Array(SIZE*SIZE);
 for(let i=0;i<SIZE*SIZE;i++) Y[i]=0.299*buf[i*3]+0.587*buf[i*3+1]+0.114*buf[i*3+2];
 const src=new Float32Array(buf);
 for(let y=0;y<SIZE;y++)for(let x=0;x<SIZE;x++){
  const p=y*SIZE+x;
  let sum=0,n=0;
  if(x>0){sum+=Y[p-1];n++;} if(x<SIZE-1){sum+=Y[p+1];n++;}
  if(y>0){sum+=Y[p-SIZE];n++;} if(y<SIZE-1){sum+=Y[p+SIZE];n++;}
  const yv=Y[p];
  if(yv>1){
    const f=(yv+amt*(yv-sum/n))/yv;
    buf[p*3]=src[p*3]*f; buf[p*3+1]=src[p*3+1]*f; buf[p*3+2]=src[p*3+2]*f;
  }
 }
}
function prepare(imgData,lift,withSharp){
 const d=imgData.data;
 const buf=new Float32Array(SIZE*SIZE*3);
 const bright=slider('sBright'), contrast=slider('sContrast'), sat=slider('sSat'), sharp=slider('sSharp');
 const ge=lift?1/1.12:1; // the gamma lift suits dithering; flat renders better without it
 for(let i=0;i<SIZE*SIZE;i++){
   let r=d[i*4], g=d[i*4+1], b=d[i*4+2];
   r=255*Math.pow(r/255,ge); g=255*Math.pow(g/255,ge); b=255*Math.pow(b/255,ge);
   r=(r-128)*contrast+128; g=(g-128)*contrast+128; b=(b-128)*contrast+128;
   r*=bright; g*=bright; b*=bright;
   const gray=0.299*r+0.587*g+0.114*b;
   buf[i*3]=gray+(r-gray)*sat; buf[i*3+1]=gray+(g-gray)*sat; buf[i*3+2]=gray+(b-gray)*sat;
 }
 if(withSharp&&sharp>0) sharpenBuf(buf,sharp*0.85);
 return buf;
}
function medianBuf(buf,k){
 const out=new Float32Array(buf.length), rad=k>>1, win=[];
 for(let y=0;y<SIZE;y++)for(let x=0;x<SIZE;x++){
  for(let c=0;c<3;c++){
   win.length=0;
   for(let dy=-rad;dy<=rad;dy++){ const yy=Math.min(SIZE-1,Math.max(0,y+dy));
     for(let dx=-rad;dx<=rad;dx++){ const xx=Math.min(SIZE-1,Math.max(0,x+dx));
       win.push(buf[(yy*SIZE+xx)*3+c]); } }
   win.sort((a,b)=>a-b);
   out[(y*SIZE+x)*3+c]=win[win.length>>1];
  }
 }
 return out;
}
function toLab(rgbBuf){
 const out=new Float32Array(rgbBuf.length);
 for(let i=0;i<SIZE*SIZE;i++){
   const lab=rgb2lab(Math.min(255,Math.max(0,rgbBuf[i*3])),Math.min(255,Math.max(0,rgbBuf[i*3+1])),Math.min(255,Math.max(0,rgbBuf[i*3+2])));
   out[i*3]=lab[0]; out[i*3+1]=lab[1]; out[i*3+2]=lab[2];
 }
 return out;
}
function quantizeLab(src,dscale){
 const buf=new Float32Array(src);
 const idx=new Uint8Array(SIZE*SIZE);
 if(dscale>0){ // Atkinson error diffusion in Lab, error scaled by dscale (1 = full)
  for(let y=0;y<SIZE;y++)for(let x=0;x<SIZE;x++){
   const p=(y*SIZE+x)*3;
   const L=buf[p],a=buf[p+1],b=buf[p+2];
   const k=nearestLab(L,a,b); idx[y*SIZE+x]=k;
   const er=(L-PAL_LAB[k][0])/8*dscale, ea=(a-PAL_LAB[k][1])/8*dscale, eb=(b-PAL_LAB[k][2])/8*dscale;
   const spread=(nx,ny)=>{if(nx>=0&&nx<SIZE&&ny<SIZE){const q=(ny*SIZE+nx)*3;buf[q]+=er;buf[q+1]+=ea;buf[q+2]+=eb;}};
   spread(x+1,y); spread(x+2,y); spread(x-1,y+1); spread(x,y+1); spread(x+1,y+1); spread(x,y+2);
  }
 } else {
  for(let i=0;i<SIZE*SIZE;i++) idx[i]=nearestLab(buf[i*3],buf[i*3+1],buf[i*3+2]);
 }
 return idx;
}
const BAYER16=(()=>{ // recursive Bayer matrix, values 0..255
 let m=[[0,2],[3,1]];
 while(m.length<16){
   const n=m.length, o=[];
   for(let y=0;y<2*n;y++){ o.push([]); for(let x=0;x<2*n;x++){
     const v=4*m[y%n][x%n];
     o[y].push(v + (y<n ? (x<n?0:2) : (x<n?3:1)));
   }}
   m=o;
 }
 return m;
})();
function bayerIdx(srcLab,swing){ // ordered dither: perturb lightness only, choose ink in Lab
 const idx=new Uint8Array(SIZE*SIZE);
 for(let y=0;y<SIZE;y++)for(let x=0;x<SIZE;x++){
   const p=(y*SIZE+x)*3;
   const t=(BAYER16[y%16][x%16]+0.5)/256-0.5;
   idx[y*SIZE+x]=nearestLab(srcLab[p]+t*swing, srcLab[p+1], srcLab[p+2]);
 }
 return idx;
}
function drawIdx(idx){
 const out=ctx.createImageData(SIZE,SIZE);
 for(let i=0;i<SIZE*SIZE;i++){const p=PANEL[idx[i]];out.data[i*4]=p[0];out.data[i*4+1]=p[1];out.data[i*4+2]=p[2];out.data[i*4+3]=255;}
 ctx.putImageData(out,0,0);
}
let srcImg=null;
function convert(){
 if(!srcImg) return;
 // cover-crop, then step the resize down in halves (better filter than one big jump)
 const side=Math.min(srcImg.width,srcImg.height);
 const crop=document.createElement('canvas'); crop.width=side; crop.height=side;
 crop.getContext('2d').drawImage(srcImg,(srcImg.width-side)/2,(srcImg.height-side)/2,side,side,0,0,side,side);
 let cur=crop;
 while(cur.width>SIZE*2){
   const half=document.createElement('canvas'); half.width=cur.width/2; half.height=cur.height/2;
   half.getContext('2d').drawImage(cur,0,0,half.width,half.height);
   cur=half;
 }
 const off=document.createElement('canvas'); off.width=SIZE; off.height=SIZE;
 off.getContext('2d').drawImage(cur,0,0,SIZE,SIZE);
 const detail=document.getElementById('mode').value==='detail';
 const imgData=off.getContext('2d').getImageData(0,0,SIZE,SIZE);
 // Lab pipeline (measured Dec 22 2026): inks chosen by CIE Lab distance —
 // RGB/redmean distance snaps neutral mid-tones to the green ink. The tag's
 // slot limit is 29,064 B (24 pages); each mode walks from its strongest
 // dither down until the encode fits BUDGET. First fit wins, the preview
 // shows that result, and a reduced fit is labeled.
 const baseLab=toLab(prepare(imgData,true,true)); // gamma lift + sliders + sharpening, in Lab
 const medLab=medianBuf(baseLab,5);
 const tries=[];
 if(detail){
   for(const d of [1,0.95,0.92,0.905,0.88,0.85,0.8,0.7,0.6,0.5,0.4,0.3]) tries.push({f:()=>quantizeLab(baseLab,d)});
   tries.push({f:()=>quantizeLab(medLab,0.35)});
   tries.push({f:()=>bayerIdx(baseLab,75)});
 } else {
   for(const s of [75,60,45,30]) tries.push({f:()=>bayerIdx(baseLab,s)});
   tries.push({f:()=>quantizeLab(baseLab,0)});
 }
 let chosen=null, reduced=false;
 for(let i=0;i<tries.length;i++){
   const idx=tries[i].f();
   const enc=encode(idx);
   if(!chosen||enc.length<chosen.enc.length) chosen={idx,enc};
   if(enc.length<=BUDGET){ reduced=i>0; break; }
 }
 if(chosen.enc.length>BUDGET){ // last resort: blocky downscale, flat Lab
   for(const s of [144,80]){
     const small=document.createElement('canvas'); small.width=s; small.height=s;
     small.getContext('2d').drawImage(off,0,0,s,s);
     const big=document.createElement('canvas'); big.width=SIZE; big.height=SIZE;
     const bx=big.getContext('2d'); bx.imageSmoothingEnabled=false;
     bx.drawImage(small,0,0,SIZE,SIZE);
     const idx=quantizeLab(medianBuf(toLab(prepare(bx.getImageData(0,0,SIZE,SIZE),true,false)),5),0);
     const enc=encode(idx);
     if(enc.length<chosen.enc.length) chosen={idx,enc};
     if(enc.length<=BUDGET){ reduced=true; break; }
   }
 }
 drawIdx(chosen.idx);
 xtek=chosen.enc;
 if(xtek.length<=BUDGET){
   meta.textContent=(reduced?'Reduced to fit the tag. ':'')+'Ready — '+xtek.length+' bytes ('+(detail?'Detail':'Compact')+').';
   setPill('Ready','ok'); up.disabled=false;
 } else {
   meta.textContent=xtek.length+' bytes — over the tag\u2019s 29,064 B limit. Try a simpler photo.';
   setPill('Too big','err'); up.disabled=true;
 }
}
cv.addEventListener('click',()=>fileEl.click());
fileEl.addEventListener('change',e=>{
 const f=e.target.files[0]; if(!f) return;
 const img=new Image();
 img.onload=()=>{ srcImg=img; convert(); };
 img.src=URL.createObjectURL(f);
});
document.getElementById('mode').addEventListener('change',convert);
let convTimer=null;
for(const id of ['sBright','sContrast','sSharp','sSat']){
 const el=document.getElementById(id);
 const out=document.getElementById('v'+id.slice(1));
 el.addEventListener('input',()=>{
   out.textContent=parseFloat(el.value).toFixed(2);
   clearTimeout(convTimer); convTimer=setTimeout(convert,120);
 });
}
async function pollDone(){
 for(let i=0;i<40;i++){
   await new Promise(r=>setTimeout(r,3000));
   let t=''; try{ const r=await fetch('/status'); t=await r.text(); }catch(e){}
   if(t.includes('SENT OK')){ setPill('Sent ✓','ok'); meta.textContent='Done — the tag is redrawing.'; return; }
   if(t.includes('failed')||t.includes('not found')){ setPill('Failed','err'); meta.textContent=t.split('\n').pop(); return; }
 }
 setPill('Timed out','err'); meta.textContent='No result after 2 min — check the log.';
}
up.addEventListener('click',async()=>{
 if(!xtek) return;
 setPill('Uploading','busy'); meta.textContent='Uploading to the ESP32…';
 try{
   const fd=new FormData();
   fd.append('file',new Blob([xtek],{type:'application/octet-stream'}),'slide.xtek');
   const r=await fetch('/upload',{method:'POST',body:fd});
   const txt=await r.text();
   if(!txt.startsWith('stored')) throw new Error(txt);
   setPill('Uploaded','ok'); meta.textContent=txt+' — now Send, then press the tag\u2019s button.';
 }catch(e){
   setPill('Failed','err'); meta.textContent='Upload failed — try again.';
 }
 refresh();
});
sendBtn.addEventListener('click',async()=>{
 if(sending) return;
 sending=true; setPill('Sending','busy'); meta.textContent='Sending — press the tag\u2019s button, keep it near the ESP32.';
 const r=await fetch('/send',{method:'POST'});
 if(r.status===400){ setPill('No image','err'); meta.textContent='Nothing uploaded yet — Upload first.'; sending=false; return; }
 await pollDone();
 sending=false;
});
document.getElementById('test').addEventListener('click',async()=>{
 setPill('Sending','busy'); meta.textContent='Test pattern — press the tag\u2019s button.';
 await fetch('/test',{method:'POST'});
 pollDone();
});
async function refresh(){
 try{const r=await fetch('/status'); const t=await r.text();
   document.getElementById('status').textContent=t;
   const L={}; t.split('\n').forEach(line=>{const i=line.indexOf(':'); if(i>0) L[line.slice(0,i).trim()]=line.slice(i+1).trim();});
   const mode=(L['mode']||'').replace('Wi-Fi client on ','').replace('setup access point ','AP ');
   const img=(L['image']||'').replace(' bytes ready',' B').replace('none uploaded','no image');
   document.getElementById('bar').textContent=mode+'  ·  '+img+'  ·  '+(L['last']||'');
 }catch(e){}
 try{const r=await fetch('/log'); const el=document.getElementById('log'); el.textContent=await r.text(); el.scrollTop=el.scrollHeight;}
 catch(e){}
}
refresh(); setInterval(refresh,4000);
</script></body></html>)HTML";
