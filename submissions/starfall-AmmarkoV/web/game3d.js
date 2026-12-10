// Out on Parole Online , the 3D client ( three.js , vendored by build.sh ).
//
// The same game and the same wire as the 2D client ( 2d.html ) : docs/CORE.md plus this game's extensions , over
// a WebSocket carrying the plain frame stream. The city is built from web/city.json ( src/citygen.c turns Out on
// Parole's world.c into it ) : every solid cell of the terrain map is a building here , everything else is
// pavement , yards , plazas , parks and asphalt you can walk on. Nothing in this file decides where anyone is :
// the server does , and this draws it.
//
// World ( x , y ) is three.js ( x , z ) , y up , one world unit to one three.js unit.
import * as THREE from "three";

// ---------------------------------------------------------------- protocol
const C_HELLO=0x01,C_MOVE=0x02,C_USE=0x03,C_LAYER=0x04,C_CHAT=0xA8,C_BUY=0xAA,C_HORN=0xAB,C_RUN=0xAC,C_TIP=0xB0,C_RACE=0xB4;
const S_WELCOME=0x81,S_STATE=0x82,S_LEAVE=0x83,S_INFO=0x84,S_RESULT=0x85,S_HOTSPOT=0x86,S_TICK_END=0x87,S_REJECT=0x88,
      S_CHAT=0xA3,S_FEED=0xA4,S_BOARD=0xA5,S_WALLET=0xA6,S_RUN=0xA7,S_HORN=0xA9,S_COPS=0xAD,S_CHASE=0xAE,S_SHOPS=0xB1,S_SHOP=0xB2,S_TIP=0xB3,S_RACE=0xB5,S_RACER=0xB6;
const SHOP_DONE=1,SHOP_BROKE=2,SHOP_WATCHED=3,SHOP_CLEAN=4,TIP_SNITCHED=1,TIP_TAKEN=2,TIP_BOUNTY=3;
const CHASE_ON=1,CHASE_LOST=2,CHASE_BUSTED=3,COP_YOURS=0x80;
const RUN_OFF=0,RUN_ON=1,RUN_DONE=2,RUN_LATE=3;
const RACE_OPEN=1,RACE_ON=2,RACE_OVER=3,RACE_START_R=80,
      RACER_ENTERED=1,RACER_WITHDRAWN=2,RACER_GO=3,RACER_CHECKPOINT=4,RACER_FINISHED=5,RACER_DNF=6,RACER_SCRATCHED=7,RACER_PRIZE=8;
const FINDS=[["loose change","#c9c3b3"],["a wallet","#b98f5a"],["a phone","#8ec9ff"],["a watch","#ffd98a"],
             ["a BRIEFCASE","#ff9de2"],["a BAG OF CASH","#7dde6a"]];
const CARS=[null,// name , price , length , width , paint , height ( Out on Parole's own models )
  ["Compact",300,19,10,"#c0392b",7.4],["Hatchback",450,21,11,"#2e86c1",7.8],["Sedan",700,24,11,"#95a5a6",7.4],["Wagon",900,25,11,"#a0522d",8],
  ["Pickup",1200,26,12,"#d4ac0d",9],["Minivan",1500,26,12,"#e8e8e8",10.5],["SUV",2200,26,13,"#2c3440",10.5],["Off-roader",3500,24,13,"#3c8d4f",10.8]];
const JACKETS=["#e67e22","#3d566e","#8e44ad","#16a085","#c0392b","#596275","#d35400","#b7950b"];
const SKIN=["#f1c27d","#e0ac69","#c68642","#8d5524","#ffdbac","#a0522d"];
const KIND_NAME={R:"the suburbs",S:"the shopping strip",B:"the boardwalk",D:"downtown",I:"the docks",P:"the park",X:"the police station",H:"the hospital"};
const WORLD=10000,CELL=25,GRID=400,KERB=0.8;
const td=new TextDecoder(),te=new TextEncoder();
const $=id=>document.getElementById(id);
const Q=new URLSearchParams(location.search);

function frame(op,body){ // body: array of [type,value]
  let n=3;const parts=[];
  for(const [t,v] of body){ if(t==="str"){const b=te.encode(v).slice(0,255);parts.push([t,b]);n+=1+b.length;}
    else{parts.push([t,v]);n+={u8:1,u32:4,f32:4}[t];} }
  const buf=new ArrayBuffer(n),dv=new DataView(buf);let p=0;
  dv.setUint16(p,n-2,true);p+=2;dv.setUint8(p++,op);
  for(const [t,v] of parts){
    if(t==="u8")dv.setUint8(p++,v);else if(t==="u32"){dv.setUint32(p,v>>>0,true);p+=4;}
    else if(t==="f32"){dv.setFloat32(p,v,true);p+=4;}else{dv.setUint8(p++,v.length);new Uint8Array(buf,p,v.length).set(v);p+=v.length;}
  }
  return new Uint8Array(buf);
}
// Where the game is : /ws on this very host and port , both when AmmarServer serves the page ( it upgrades /ws
// and hands the socket to the game server ) and through the challenge's bridge. ?ws=... overrides it.
async function wsURL(){
  const proto=location.protocol==="https:"?"wss://":"ws://";
  if(Q.get("ws"))return Q.get("ws");
  return proto+location.host+"/ws";
}

// ---------------------------------------------------------------- sounds ( Out on Parole's CC0 effects )
const SFX={};let soundOn=true;
for(const n of ["cash","pickup","door","ui","punch"]){const a=new Audio("sfx/"+n+".ogg");a.preload="auto";SFX[n]=a;}
function play(n,vol=0.6,rate=1){if(!soundOn)return;const a=SFX[n];if(!a)return;try{const c=a.cloneNode();c.volume=vol;c.playbackRate=rate;c.play().catch(()=>{});}catch(e){}}

// the engine , the tyres , the horn and the crunch are synthesized ( WebAudio ) : no files
let actx=null,master=null,eng=null,tyres=null,noiseBuf=null;
function audioInit(){
  if(actx)return;try{actx=new (window.AudioContext||window.webkitAudioContext)();}catch(e){return;}
  master=actx.createGain();master.gain.value=soundOn?1:0;master.connect(actx.destination);
  const o1=actx.createOscillator(),o2=actx.createOscillator(),lp=actx.createBiquadFilter(),g=actx.createGain(),sub=actx.createGain();
  o1.type="sawtooth";o2.type="square";lp.type="lowpass";lp.frequency.value=400;lp.Q.value=2;g.gain.value=0;sub.gain.value=0.6;
  o1.connect(lp);o2.connect(sub);sub.connect(lp);lp.connect(g);g.connect(master);o1.start();o2.start();eng={o1,o2,lp,g};
  noiseBuf=actx.createBuffer(1,actx.sampleRate*2,actx.sampleRate);const d=noiseBuf.getChannelData(0);for(let i=0;i<d.length;i++)d[i]=Math.random()*2-1;
  const ns=actx.createBufferSource(),bp=actx.createBiquadFilter(),tg=actx.createGain();ns.buffer=noiseBuf;ns.loop=true;
  bp.type="bandpass";bp.frequency.value=2200;bp.Q.value=7;tg.gain.value=0;ns.connect(bp);bp.connect(tg);tg.connect(master);ns.start();tyres={g:tg,bp};
}
let siren=null;
function sirenInit(){const o=actx.createOscillator(),lfo=actx.createOscillator(),lg=actx.createGain(),g=actx.createGain(),lp=actx.createBiquadFilter();
  o.type="triangle";o.frequency.value=930;lfo.type="sine";lfo.frequency.value=0.55;lg.gain.value=330;lp.type="lowpass";lp.frequency.value=3000;g.gain.value=0;
  lfo.connect(lg);lg.connect(o.frequency);o.connect(lp);lp.connect(g);g.connect(master);o.start();lfo.start();siren={g,lfo};}
// the nearest police car's siren : a slow wail , a fast yelp when it's after you
function sirenSound(d,yours){if(!actx)return;if(!siren)sirenInit();const t=actx.currentTime;
  siren.g.gain.setTargetAtTime(d<450?0.075*Math.pow(1-d/450,1.5):0,t,0.15);siren.lfo.frequency.setTargetAtTime(yours?2.4:0.55,t,0.3);}
function soundGain(){if(master)master.gain.setTargetAtTime(soundOn?1:0,actx.currentTime,0.05);}
function engineSound(on,v,thr,sk){
  if(!actx)return;const t=actx.currentTime,av=Math.abs(v);
  const gear=av<26?0:av<52?1:av<78?2:3,lo=[0,26,52,78][gear],hi=[26,52,78,104][gear],rpm=on?0.22+0.78*clamp((av-lo)/(hi-lo),0,1):0;
  const f=34+rpm*58+gear*5;
  eng.o1.frequency.setTargetAtTime(f,t,0.06);eng.o2.frequency.setTargetAtTime(f/2,t,0.06);
  eng.lp.frequency.setTargetAtTime(260+rpm*700+thr*600,t,0.08);eng.g.gain.setTargetAtTime(on?0.035+0.045*thr+0.02*rpm:0,t,0.12);
  tyres.g.gain.setTargetAtTime(on?sk*0.11:0,t,0.05);tyres.bp.frequency.setTargetAtTime(1700+av*9,t,0.1);
}
function noiseHit(f,cut,len,vol){if(!actx)return;const t=actx.currentTime,s=actx.createBufferSource(),lp=actx.createBiquadFilter(),g=actx.createGain();
  s.buffer=noiseBuf;lp.type="lowpass";lp.frequency.value=cut;g.gain.setValueAtTime(vol*f,t);g.gain.exponentialRampToValueAtTime(0.001,t+len);
  s.connect(lp);lp.connect(g);g.connect(master);s.start(t,Math.random());s.stop(t+len+0.05);}
function thud(f){noiseHit(0.4+f,220,0.35,0.9);}
function scrape(){noiseHit(1,3000,0.12,0.12);}
function horn(x,y,mine){if(!actx)return;const d=Math.hypot(x-me.x,y-me.y),vol=(mine?0.13:0.16)*clamp(1-d/170,0.08,1);
  const t=actx.currentTime,g=actx.createGain(),lp=actx.createBiquadFilter();lp.type="lowpass";lp.frequency.value=2200;
  g.gain.setValueAtTime(0,t);g.gain.linearRampToValueAtTime(vol,t+0.015);g.gain.setValueAtTime(vol,t+0.33);g.gain.linearRampToValueAtTime(0,t+0.4);
  lp.connect(g);g.connect(master);for(const fr of [370,466]){const o=actx.createOscillator();o.type="square";o.frequency.value=fr;o.connect(lp);o.start(t);o.stop(t+0.42);}}

// a race's countdown , checkpoints and finish : a short sine blip
function beep(freq,len=0.14,vol=0.12){if(!actx)return;const t=actx.currentTime,o=actx.createOscillator(),g=actx.createGain();o.type="triangle";o.frequency.value=freq;
  g.gain.setValueAtTime(0,t);g.gain.linearRampToValueAtTime(vol,t+0.01);g.gain.exponentialRampToValueAtTime(0.001,t+len);o.connect(g);g.connect(master);o.start(t);o.stop(t+len+0.02);}

function hash(a,b){let h=(a*374761393+b*668265263)|0;h=(h^(h>>>13))*1274126177|0;return((h^(h>>>16))>>>0)/4294967296;}
const clamp=(v,a,b)=>v<a?a:v>b?b:v;
function angDiff(a,b){let d=a-b;while(d>Math.PI)d-=2*Math.PI;while(d<-Math.PI)d+=2*Math.PI;return d;}
function lerpAng(a,b,k){return a+angDiff(b,a)*k;}
const col=h=>new THREE.Color(h);

// ---------------------------------------------------------------- renderer , scene , lights
let renderer;
// ?view=x,y[,yaw] looks at a spot of the city without joining ( and keeps the frame for screenshots ) ;
// &crowd=N stands N figures and cars around it , to look at the models
const VIEW=Q.get("view")?Q.get("view").split(",").map(Number):null;
try{renderer=new THREE.WebGLRenderer({canvas:$("c"),antialias:true,powerPreference:"high-performance",preserveDrawingBuffer:!!VIEW});}
catch(e){if(!VIEW)location.replace("2d.html"+location.search);throw e;}
renderer.setPixelRatio(Math.min(2,devicePixelRatio||1));
renderer.shadowMap.enabled=true;renderer.shadowMap.type=THREE.PCFSoftShadowMap;
const scene=new THREE.Scene();
const camera=new THREE.PerspectiveCamera(55,1,2,4200);
const SKY_DAY=col("#a9cbe6"),SKY_DUSK=col("#e39a6a"),SKY_NIGHT=col("#0b1024");
scene.background=SKY_DAY.clone();
scene.fog=new THREE.Fog(SKY_DAY.clone(),500,2400);
const hemi=new THREE.HemisphereLight(0xe4ecff,0x5a5040,1.1);scene.add(hemi);
const sun=new THREE.DirectionalLight(0xfff1d6,2.4);
sun.castShadow=true;sun.shadow.mapSize.set(2048,2048);
Object.assign(sun.shadow.camera,{left:-360,right:360,top:360,bottom:-360,near:10,far:2400});
sun.shadow.bias=-0.0004;sun.shadow.normalBias=0.6;
scene.add(sun,sun.target);
// the lamps nearest the player light the street at night ( a few real lights , moved around , not thousands )
const LAMP_LIGHTS=8,lampLights=[];
for(let i=0;i<LAMP_LIGHTS;i++){const l=new THREE.PointLight(0xffc27a,0,170,1.5);l.position.set(0,-100,0);scene.add(l);lampLights.push(l);}
const headLight=new THREE.SpotLight(0xfff4d0,0,320,0.5,0.6,1.2);scene.add(headLight,headLight.target);
function resize(){const w=innerWidth,h=innerHeight;renderer.setSize(w,h,false);camera.aspect=w/h;camera.updateProjectionMatrix();}
addEventListener("resize",resize);resize();

// ---------------------------------------------------------------- textures , drawn here : no image files
function canvasTex(w,h,draw,srgb=true){const c=document.createElement("canvas");c.width=w;c.height=h;draw(c.getContext("2d"),w,h);
  const t=new THREE.CanvasTexture(c);t.wrapS=t.wrapT=THREE.RepeatWrapping;if(srgb)t.colorSpace=THREE.SRGBColorSpace;t.anisotropy=4;return t;}
// low-rise walls : 8 x 8 bays of a window each , white so the vertex colour tints the wall ; a matching map of
// which windows are lit at night
const BAYS=8;
const litPattern=[];for(let i=0;i<BAYS*BAYS;i++)litPattern.push(hash(i,77)<0.42);
const facadeTex=canvasTex(512,512,(g,w,h)=>{const b=w/BAYS;g.fillStyle="#fff";g.fillRect(0,0,w,h);
  for(let j=0;j<BAYS;j++)for(let i=0;i<BAYS;i++){const x=i*b,y=j*b;g.fillStyle="#d8d8d8";g.fillRect(x+b*.2,y+b*.18,b*.6,b*.6);
    g.fillStyle=hash(i,j)<0.5?"#33404f":"#3d4a5c";g.fillRect(x+b*.25,y+b*.23,b*.5,b*.5);g.fillStyle="#ffffff30";g.fillRect(x+b*.25,y+b*.23,b*.5,b*.12);}});
const facadeLit=canvasTex(512,512,(g,w,h)=>{const b=w/BAYS;g.fillStyle="#000";g.fillRect(0,0,w,h);
  for(let j=0;j<BAYS;j++)for(let i=0;i<BAYS;i++)if(litPattern[j*BAYS+i]){g.fillStyle=hash(i,j+9)<0.7?"#ffcf86":"#cfe0ff";g.fillRect(i*b+b*.25,j*b+b*.23,b*.5,b*.5);}});
// towers : a glass curtain wall , 8 x 16 floors of it
const towerTex=canvasTex(256,512,(g,w,h)=>{const bw=w/8,bh=h/16;g.fillStyle="#7d8ea3";g.fillRect(0,0,w,h);
  for(let j=0;j<16;j++)for(let i=0;i<8;i++){const v=hash(i*3,j*5);g.fillStyle=`rgb(${40+v*30|0},${58+v*30|0},${78+v*34|0})`;g.fillRect(i*bw+2,j*bh+3,bw-4,bh-5);}});
const towerLit=canvasTex(256,512,(g,w,h)=>{const bw=w/8,bh=h/16;g.fillStyle="#000";g.fillRect(0,0,w,h);
  for(let j=0;j<16;j++)for(let i=0;i<8;i++)if(hash(i+40,j+11)<0.33){g.fillStyle=hash(i,j)<0.75?"#ffd99a":"#bcd6ff";g.fillRect(i*bw+2,j*bh+3,bw-4,bh-5);}});
function signTex(text,bg,fg,w=512,h=128){return canvasTex(w,h,(g)=>{g.fillStyle=bg;g.fillRect(0,0,w,h);g.fillStyle=fg;g.font=`900 ${h*0.62|0}px system-ui,sans-serif`;
  g.textAlign="center";g.textBaseline="middle";g.fillText(text,w/2,h/2+4);});}

const M={
  ground:new THREE.MeshLambertMaterial({vertexColors:true}),
  plain:new THREE.MeshLambertMaterial({vertexColors:true}),
  facade:new THREE.MeshLambertMaterial({vertexColors:true,map:facadeTex,emissive:0xffffff,emissiveMap:facadeLit,emissiveIntensity:0}),
  tower:new THREE.MeshLambertMaterial({vertexColors:true,map:towerTex,emissive:0xffffff,emissiveMap:towerLit,emissiveIntensity:0}),
  lamp:new THREE.MeshLambertMaterial({color:0x3a3a36,emissive:0xffd08a,emissiveIntensity:0}),
};

// ---------------------------------------------------------------- the city's geometry : merged per 1,000 x 1,000 chunk
const CH=1000,NCH=10;
class Geo{
  constructor(){this.p=[];this.n=[];this.c=[];this.u=[];}
  // a planar polygon ( 3 or 4 points ) ; `inside` is any point behind it , so the winding faces out
  face(pts,color,uvs,inside){
    const [a,b,c]=pts;
    let nx=(b[1]-a[1])*(c[2]-a[2])-(b[2]-a[2])*(c[1]-a[1]),ny=(b[2]-a[2])*(c[0]-a[0])-(b[0]-a[0])*(c[2]-a[2]),nz=(b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0]);
    const l=Math.hypot(nx,ny,nz)||1;nx/=l;ny/=l;nz/=l;
    if(inside){let cx=0,cy=0,cz=0;for(const p of pts){cx+=p[0];cy+=p[1];cz+=p[2];}cx/=pts.length;cy/=pts.length;cz/=pts.length;
      if(nx*(cx-inside[0])+ny*(cy-inside[1])+nz*(cz-inside[2])<0){pts=pts.slice().reverse();if(uvs)uvs=uvs.slice().reverse();nx=-nx;ny=-ny;nz=-nz;}}
    const idx=pts.length===4?[0,1,2,0,2,3]:[0,1,2];
    for(const i of idx){const p=pts[i];this.p.push(p[0],p[1],p[2]);this.n.push(nx,ny,nz);this.c.push(color.r,color.g,color.b);
      if(uvs)this.u.push(uvs[i][0],uvs[i][1]);else this.u.push(0,0);}
  }
  mesh(mat){const g=new THREE.BufferGeometry();g.setAttribute("position",new THREE.Float32BufferAttribute(this.p,3));
    g.setAttribute("normal",new THREE.Float32BufferAttribute(this.n,3));g.setAttribute("color",new THREE.Float32BufferAttribute(this.c,3));
    g.setAttribute("uv",new THREE.Float32BufferAttribute(this.u,2));g.computeBoundingSphere();return new THREE.Mesh(g,mat);}
}
const chunks=new Map();
function G(x,z,mat){const cx=clamp(Math.floor(x/CH),0,NCH-1),cz=clamp(Math.floor(z/CH),0,NCH-1),k=cz*NCH+cx;
  let ch=chunks.get(k);if(!ch){ch={};chunks.set(k,ch);}return ch[mat]||(ch[mat]=new Geo());}

// a flat rectangle on the ground at height y
function flat(mat,x0,z0,x1,z1,y,c){G((x0+x1)/2,(z0+z1)/2,mat).face([[x0,y,z0],[x0,y,z1],[x1,y,z1],[x1,y,z0]],c,null,[(x0+x1)/2,y-1,(z0+z1)/2]);}
// an axis-aligned box ; walls get uvs in units of ( uw , vh ) so a texture repeats by bay and floor
function box(mat,x0,z0,x1,z1,y0,y1,c,o={}){
  const g=G((x0+x1)/2,(z0+z1)/2,mat),ins=[(x0+x1)/2,(y0+y1)/2,(z0+z1)/2],uw=o.uw||1e9,vh=o.vh||1e9,u0=o.u0||0,v0=(o.v0||0)+y0/vh,v1=(o.v0||0)+y1/vh;
  const wall=(a,b,len)=>g.face([[a[0],y0,a[1]],[b[0],y0,b[1]],[b[0],y1,b[1]],[a[0],y1,a[1]]],o.side||c,[[u0,v0],[u0+len/uw,v0],[u0+len/uw,v1],[u0,v1]],ins);
  if(o.top!==false)g.face([[x0,y1,z0],[x0,y1,z1],[x1,y1,z1],[x1,y1,z0]],o.topColor||c,null,ins);
  if(o.walls!==false){wall([x0,z1],[x1,z1],x1-x0);wall([x1,z0],[x0,z0],x1-x0);wall([x1,z1],[x1,z0],z1-z0);wall([x0,z0],[x0,z1],z1-z0);}
}
// a pitched roof over a rectangle , its ridge along the longer side
function gable(mat,x0,z0,x1,z1,yb,h,c,cg,ov=1.6){
  const g=G((x0+x1)/2,(z0+z1)/2,mat),alongX=(x1-x0)>=(z1-z0),yr=yb+h,ins=[(x0+x1)/2,yb+h*0.3,(z0+z1)/2];
  if(alongX){const zm=(z0+z1)/2,X0=x0-ov,X1=x1+ov,Z0=z0-ov,Z1=z1+ov;
    g.face([[X0,yb,Z0],[X1,yb,Z0],[X1,yr,zm],[X0,yr,zm]],c,null,ins);g.face([[X0,yb,Z1],[X1,yb,Z1],[X1,yr,zm],[X0,yr,zm]],c,null,ins);
    g.face([[x0,yb,z0],[x0,yb,z1],[x0,yr,zm]],cg,null,ins);g.face([[x1,yb,z0],[x1,yb,z1],[x1,yr,zm]],cg,null,ins);}
  else{const xm=(x0+x1)/2,X0=x0-ov,X1=x1+ov,Z0=z0-ov,Z1=z1+ov;
    g.face([[X0,yb,Z0],[X0,yb,Z1],[xm,yr,Z1],[xm,yr,Z0]],c,null,ins);g.face([[X1,yb,Z0],[X1,yb,Z1],[xm,yr,Z1],[xm,yr,Z0]],c,null,ins);
    g.face([[x0,yb,z0],[x1,yb,z0],[xm,yr,z0]],cg,null,ins);g.face([[x0,yb,z1],[x1,yb,z1],[xm,yr,z1]],cg,null,ins);}
}
// low-poly blobs and cones for trees , palms and umbrellas
const ICO=(()=>{const g=new THREE.IcosahedronGeometry(1,0);const p=g.attributes.position.array,out=[];for(let i=0;i<p.length;i+=9)out.push([[p[i],p[i+1],p[i+2]],[p[i+3],p[i+4],p[i+5]],[p[i+6],p[i+7],p[i+8]]]);return out;})();
function blob(mat,x,y,z,rx,ry,rz,c){const g=G(x,z,mat);for(const t of ICO)g.face(t.map(v=>[x+v[0]*rx,y+v[1]*ry,z+v[2]*rz]),c,null,[x,y,z]);}
function cone(mat,x,y,z,r,h,c,n=8){const g=G(x,z,mat);for(let i=0;i<n;i++){const a=i/n*Math.PI*2,b=(i+1)/n*Math.PI*2;
  g.face([[x+Math.cos(a)*r,y,z+Math.sin(a)*r],[x+Math.cos(b)*r,y,z+Math.sin(b)*r],[x,y+h,z]],c,null,[x,y+h*0.2,z]);}}
function disc(mat,x,y,z,rx,rz,c,n=18){const g=G(x,z,mat);for(let i=0;i<n;i++){const a=i/n*Math.PI*2,b=(i+1)/n*Math.PI*2;
  g.face([[x,y,z],[x+Math.cos(a)*rx,y,z+Math.sin(a)*rz],[x+Math.cos(b)*rx,y,z+Math.sin(b)*rz]],c,null,[x,y-1,z]);}}
function tree(x,z,y,s,c){box("plain",x-0.9*s,z-0.9*s,x+0.9*s,z+0.9*s,y,y+9*s,TRUNK);blob("plain",x,y+13*s,z,6.5*s,6*s,6.5*s,c);blob("plain",x+2*s,y+17*s,z-1*s,4.2*s,4*s,4.2*s,c.clone().offsetHSL(0,0,0.04));}
function palm(x,z,y,s){for(let i=0;i<6;i++){const k=i/6;box("plain",x-0.8+k*2,z-0.8,x+0.8+k*2,z+0.8,y+i*4*s,y+(i+1)*4*s,TRUNK);}
  const tx=x+2.4,ty=y+24*s;for(let i=0;i<6;i++){const a=i/6*Math.PI*2;blob("plain",tx+Math.cos(a)*5*s,ty-1,z+Math.sin(a)*5*s,5*s,0.8,2*s,PALM);}}

// per-cell : the building on it ( index into solids , -1 none ) and the top of whatever stands there , for the
// camera's line of sight ; and whether the cell is a raised lot ( the kerb ) for where feet go
let solidAt=null,topAt=null,raised=null,terr=null;
const lamps=[];
const TRUNK=col("#5d4630"),PALM=col("#4f8a3a");
const GROUND={R:"#4f7a3c",S:"#5a5a58",B:"#d9c494",D:"#7b7e86",I:"#6d675c",P:"#3f7a37",X:"#55585f",H:"#62656b"};
let city=null;const blockRects=[],solidRects=[];let mini=null;
function spans(a,e,ss){const out=[];let cur=a;for(const [s,w] of ss){out.push([cur,s-1]);cur=s+w;}out.push([cur,e]);return out;}

function buildCity(c){
  city=c;const C=c.cell;
  solidAt=new Int32Array(GRID*GRID).fill(-1);topAt=new Float32Array(GRID*GRID);raised=new Uint8Array(GRID*GRID);
  c.solids.forEach((s,i)=>{const [c0,r0,c1,r1,k]=s;const r={k,c0,r0,c1,r1,x0:c0*C,z0:r0*C,x1:(c1+1)*C,z1:(r1+1)*C,h:hash(c0,r0)};
    r.height=heightOf(r);solidRects.push(r);for(let y=r0;y<=r1;y++)for(let x=c0;x<=c1;x++){solidAt[y*GRID+x]=i;topAt[y*GRID+x]=r.height;}});
  const lots=[];
  for(const b of c.blocks){const [c0,r0,c1,r1]=b.r;blockRects.push({k:b.k,x0:c0*C,z0:r0*C,x1:(c1+1)*C,z1:(r1+1)*C});
    for(const [xa,xb] of spans(c0,c1,b.sx))for(const [ya,yb] of spans(r0,r1,b.sy)){
      lots.push({k:b.k,c0:xa,r0:ya,c1:xb,r1:yb,x0:xa*C,z0:ya*C,x1:(xb+1)*C,z1:(yb+1)*C,h:hash(xa*7+b.i,ya*13+b.j)});
      for(let y=ya;y<=yb;y++)for(let x=xa;x<=xb;x++)raised[y*GRID+x]=1;}}

  // the terrain map , rebuilt from the city exactly as src/citygen.c writes terrain.txt ( streets 3 : on foot and
  // by car , the rest 1 : on foot , buildings 0 ). The client runs the server's movement rule over it to predict
  // your own player.
  terr=new Uint8Array(GRID*GRID).fill(1);
  for(const [a,w] of c.cols)for(let y=0;y<GRID;y++)terr.fill(3,y*GRID+a,y*GRID+a+w);
  for(const [a,w] of c.rows)terr.fill(3,a*GRID,(a+w)*GRID);
  for(const b of c.blocks){const [c0,r0,c1,r1]=b.r;
    for(const [a,w] of b.sx)for(let y=r0;y<=r1;y++)terr.fill(3,y*GRID+a,y*GRID+a+w);
    for(const [a,w] of b.sy)for(let y=a;y<a+w;y++)terr.fill(3,y*GRID+c0,y*GRID+c1+1);}
  for(const [c0,r0,c1,r1] of c.solids)for(let y=r0;y<=r1;y++)terr.fill(0,y*GRID+c0,y*GRID+c1+1);
  // the strips left between the arterials and the blocks are pavement on the map ( foot only ) : kerbed like any
  const EPAVE=col("#9a9da3"),ESIDE=col("#7d8086");
  for(let y=0;y<GRID;y++)for(let x=0;x<GRID;){const i=y*GRID+x;if(terr[i]!==1||raised[i]){x++;continue;}
    let e=x;while(e+1<GRID&&terr[y*GRID+e+1]===1&&!raised[y*GRID+e+1])e++;
    box("ground",x*C,y*C,(e+1)*C,(y+1)*C,0,KERB,EPAVE,{side:ESIDE});raised.fill(1,i,y*GRID+e+1);x=e+1;}

  // asphalt under everything , the rest of the city beyond the west and north edges , the sea east and south
  const base=new THREE.Mesh(new THREE.PlaneGeometry(WORLD,WORLD).rotateX(-Math.PI/2).translate(WORLD/2,0,WORLD/2),new THREE.MeshLambertMaterial({color:0x3a3c41}));
  base.receiveShadow=true;scene.add(base);
  const outer=new THREE.Mesh(new THREE.PlaneGeometry(60000,60000).rotateX(-Math.PI/2).translate(WORLD/2,-0.6,WORLD/2),new THREE.MeshLambertMaterial({color:0x34363a}));scene.add(outer);
  const seaMat=new THREE.MeshLambertMaterial({color:0x1f5878});
  const sea1=new THREE.Mesh(new THREE.PlaneGeometry(30000,60000).rotateX(-Math.PI/2).translate(WORLD+15000+60,-0.3,WORLD/2),seaMat);
  const sea2=new THREE.Mesh(new THREE.PlaneGeometry(60000,30000).rotateX(-Math.PI/2).translate(WORLD/2,-0.3,WORLD+15000+60),seaMat);scene.add(sea1,sea2);
  box("plain",WORLD,-60,WORLD+60,WORLD+60,-0.6,0,col("#d9c494"),{walls:false});box("plain",-60,WORLD,WORLD+60,WORLD+60,-0.6,0,col("#d9c494"),{walls:false});

  // lane markings and zebra crossings on the arterials
  const YEL=col("#d9b23c"),WHT=col("#dcdcd2");
  for(const [a,w,av] of c.cols){const x=(a+w/2)*C;
    for(let z=0;z<WORLD;z+=CH){if(av){flat("ground",x-2.2,z,x-1.2,z+CH,0.15,YEL);flat("ground",x+1.2,z,x+2.2,z+CH,0.15,YEL);}
      else for(let d=z;d<z+CH;d+=24)flat("ground",x-0.5,d,x+0.5,d+11,0.15,WHT);}}
  for(const [a,w,av] of c.rows){const z=(a+w/2)*C;
    for(let x=0;x<WORLD;x+=CH){if(av){flat("ground",x,z-2.2,x+CH,z-1.2,0.15,YEL);flat("ground",x,z+1.2,x+CH,z+2.2,0.15,YEL);}
      else for(let d=x;d<x+CH;d+=24)flat("ground",d,z-0.5,d+11,z+0.5,0.15,WHT);}}
  for(const [ca,cw] of c.cols)for(const [ra,rw] of c.rows){const x0=ca*C,z0=ra*C,x1=(ca+cw)*C,z1=(ra+rw)*C;
    for(let x=x0+3;x<x1-2;x+=7){flat("ground",x,z0-11,x+3.5,z0-2,0.2,WHT);flat("ground",x,z1+2,x+3.5,z1+11,0.2,WHT);}
    for(let z=z0+3;z<z1-2;z+=7){flat("ground",x0-11,z,x0-2,z+3.5,0.2,WHT);flat("ground",x1+2,z,x1+11,z+3.5,0.2,WHT);}}

  for(const l of lots)buildLot(l);
  for(const s of solidRects)buildSolid(s);
  buildLamps(c);

  for(const ch of chunks.values())for(const [mat,g] of Object.entries(ch)){
    const m=g.mesh(M[mat]);m.receiveShadow=true;m.castShadow=(mat!=="ground");m.matrixAutoUpdate=false;scene.add(m);}
  chunks.clear();
  buildMini();
}

// heights in world units : a person is about 10.5 ( 1.8 m ) , so a floor is about 13-14
function heightOf(s){switch(s.k){case "h":return 37;case "s":return 30+s.h*16;case "b":return 18;case "T":return 180+Math.pow(s.h,1.5)*420;
  case "W":return 55;case "X":return 64;case "H":return 110;default:return 30;}}
function solidIn(l,m=0){for(let y=l.r0-m;y<=l.r1+m;y++)for(let x=l.c0-m;x<=l.c1+m;x++){if(x<0||y<0||x>=GRID||y>=GRID)continue;const i=solidAt[y*GRID+x];if(i>=0)return solidRects[i];}return null;}
// a spot is clear if no building is within `m` units of it
function clear(x,z,m){for(let y=Math.floor((z-m)/CELL);y<=Math.floor((z+m)/CELL);y++)for(let xx=Math.floor((x-m)/CELL);xx<=Math.floor((x+m)/CELL);xx++){
  if(xx<0||y<0||xx>=GRID||y>=GRID)return false;if(solidAt[y*GRID+xx]>=0)return false;}return true;}
function scatterTrees(l,n,y,palette,palms=false){const p=10;
  for(let i=0,placed=0;i<n*4&&placed<n;i++){const x=l.x0+p+hash(i,l.x0)*(l.x1-l.x0-2*p),z=l.z0+p+hash(l.z0,i+3)*(l.z1-l.z0-2*p);
    if(!clear(x,z,12))continue;placed++;
    if(palms)palm(x,z,y,1.25+hash(i,i)*0.35);else tree(x,z,y,1.15+hash(i,7)*0.6,col(palette[(i+Math.floor(l.h*7))%palette.length]));}}

function buildLot(l){
  const PAVE=l.k==="B"?col("#e2d3a8"):col("#9a9da3"),y=KERB+0.15,p=5;
  box("ground",l.x0,l.z0,l.x1,l.z1,0,KERB,PAVE,{side:col("#7d8086")});            // the kerb and pavement
  const x0=l.x0+p,z0=l.z0+p,x1=l.x1-p,z1=l.z1-p;
  flat("ground",x0,z0,x1,z1,y,col(GROUND[l.k]));
  const s=solidIn(l),hh=l.h;
  switch(l.k){
    case "R":{ // a yard : a driveway from the house to the street , a tree or two , a hedge along the front
      if(s){const cx=(s.x0+s.x1)/2;flat("ground",cx-6,s.z1,cx+6,z1,y+0.12,col("#a2a29d"));}
      scatterTrees(l,1+Math.floor(hh*3),y,["#2f6b2a","#3b7a31","#4a8a35","#2e5e2a"]);
      box("plain",x0,z1-2.2,x0+(x1-x0)*0.3,z1,y,y+3,col("#2f5f28"));
      break;}
    case "S":{ // parking in front of the shop , white bays
      const pz=s?s.z1+3:z0;flat("ground",x0+2,pz,x1-2,z1-2,y+0.12,col("#45474b"));
      for(let x=x0+8;x<x1-6;x+=13)flat("ground",x,pz+2,x+0.8,pz+16,y+0.24,col("#d8d8d0"));
      break;}
    case "B":{ // sand , umbrellas , towels , palms
      for(let i=0;i<8;i++){const ux=x0+8+hash(i,l.x0)*(x1-x0-16),uz=z0+8+hash(l.z0,i)*(z1-z0-16);if(!clear(ux,uz,9))continue;
        const uc=col(["#ff6b6b","#4dabf7","#ffd43b","#69db7c","#f783ac"][(i+Math.floor(hh*5))%5]);
        if(i%2){flat("ground",ux-4,uz-2,ux+4,uz+2,y+0.14,uc);}
        else{box("plain",ux-0.3,uz-0.3,ux+0.3,uz+0.3,y,y+11,col("#eeeeee"));cone("plain",ux,y+9,uz,7,3,uc);}}
      scatterTrees(l,2,y,[],true);
      for(let x=x0;x<x1;x+=7)box("ground",x,z1-10,x+6,z1-1,y,y+0.6,col("#9a7348"),{walls:false});      // boardwalk planks
      break;}
    case "D":{ // a plaza : paving , planters with trees
      for(let x=x0;x<x1;x+=16)flat("ground",x,z0,x+0.6,z1,y+0.1,col("#6c6f76"));
      for(let z=z0;z<z1;z+=16)flat("ground",x0,z,x1,z+0.6,y+0.1,col("#6c6f76"));
      for(const [tx,tz] of [[x0+9,z0+9],[x1-9,z0+9],[x0+9,z1-9],[x1-9,z1-9]])if(clear(tx,tz,8)){box("plain",tx-5,tz-5,tx+5,tz+5,y,y+2.5,col("#8a8478"));tree(tx,tz,y+2.5,1.0,col("#2f6b2a"));}
      break;}
    case "I":{ // a yard : stacks of pallets , yellow lines
      flat("ground",x0+3,z0+3,x0+4,z1-3,y+0.14,col("#d9b23c"));flat("ground",x1-4,z0+3,x1-3,z1-3,y+0.14,col("#d9b23c"));
      const cc=["#a83a2a","#2a5fa8","#c9862a","#3a8a4a","#7a7a7a"];
      for(let i=0;i<6;i++){const cx=x0+8+hash(l.x0+i,l.z0)*(x1-x0-16),cz=z0+8+hash(l.z0,l.x0+i)*(z1-z0-16);if(!clear(cx,cz,9))continue;
        box("plain",cx-4,cz-3,cx+4,cz+3,y,y+2.5,col(cc[(i+Math.floor(hh*5))%5]));}
      break;}
    case "P":{ // the park : paths , a pond , a lot of trees
      const mx=(x0+x1)/2,mz=(z0+z1)/2;flat("ground",x0,mz-4,x1,mz+4,y+0.1,col("#c4b48c"));flat("ground",mx-4,z0,mx+4,z1,y+0.1,col("#c4b48c"));
      disc("ground",x0+(x1-x0)*0.72,y+0.14,z0+(z1-z0)*0.72,(x1-x0)*0.12,(z1-z0)*0.09,col("#2a5d7a"),24);
      scatterTrees(l,Math.floor((x1-x0)*(z1-z0)/2600),y,["#2b6326","#367a2d","#2e6a2a","#40802f"]);
      break;}
    case "X":case "H":{for(let i=0;i<10;i++)flat("ground",x0+12+i*14,z1-26,x0+12.8+i*14,z1-8,y+0.1,col("#d8d8d0"));break;}
  }
}

const WALLS=["#efe4cc","#f4f1ea","#d9e3ec","#e8d4b8","#c98f72","#e6dccd","#cbd5c0"];
const ROOFS=["#7a3b2e","#5d4b3c","#3f4a56","#8a6a3a","#6b2f2f"];
function buildSolid(s){
  const i=2,x0=s.x0+i,z0=s.z0+i,x1=s.x1-i,z1=s.z1-i,H=s.height,hh=s.h,u0=hh*4;
  switch(s.k){
    case "h":{ // a house : two floors under a pitched roof , a chimney on some
      const wc=col(WALLS[Math.floor(hh*WALLS.length)]),rc=col(ROOFS[Math.floor(hash(s.c0,9)*ROOFS.length)]),wall=26;
      box("facade",x0,z0,x1,z1,KERB,KERB+wall,wc,{uw:8*13,vh:8*13,u0,top:false});
      gable("plain",x0,z0,x1,z1,KERB+wall,11,rc,wc,2.2);
      if(hh>0.4)box("plain",x0+8,z0+6,x0+14,z0+12,KERB+wall,KERB+wall+18,col("#7a5a4a"));
      box("plain",(x0+x1)/2-4,z1,(x0+x1)/2+4,z1+0.6,KERB,KERB+13,col("#5a3d2a"),{top:false});          // the front door
      break;}
    case "s":{ // a shop : a flat roof with a parapet , a striped awning over the parking
      const wc=col(["#b9bdc4","#cbbfae","#a49a8c","#b8a99a","#d6cdbf"][Math.floor(hh*5)]),top=KERB+H;
      box("facade",x0,z0,x1,z1,KERB,top,wc,{uw:8*16,vh:8*15,u0,topColor:col("#55575c")});
      box("plain",x0,z0,x1,z0+1.5,top,top+3,wc);box("plain",x0,z1-1.5,x1,z1,top,top+3,wc);
      const aw=col(["#c0392b","#2e86c1","#27ae60","#d4ac0d","#8e44ad","#e67e22"][Math.floor(hh*6)]),wh=col("#f2efe6");
      for(let x=x0,k=0;x<x1;x+=8,k++){const g=G(x,z1,"plain"),xe=Math.min(x1,x+8),ins=[x+4,KERB+12,z1];
        g.face([[x,KERB+18,z1],[xe,KERB+18,z1],[xe,KERB+14.5,z1+10],[x,KERB+14.5,z1+10]],k%2?wh:aw,null,ins);}
      box("plain",x0+4,z1,x1-4,z1+0.8,KERB+20,KERB+26,aw);                                         // the sign band
      break;}
    case "b":{ // a beach shack
      const top=KERB+H,aw=col(["#e74c3c","#16a085","#f39c12","#2980b9"][Math.floor(hh*4)]);
      box("facade",x0,z0,x1,z1,KERB,top,col("#f1ead9"),{uw:8*12,vh:8*13,u0,topColor:col("#b98f5a")});
      for(let x=x0,k=0;x<x1;x+=7,k++){const g=G(x,z1,"plain"),xe=Math.min(x1,x+7);g.face([[x,top-1,z1],[xe,top-1,z1],[xe,top-4.5,z1+9],[x,top-4.5,z1+9]],k%2?col("#fff"):aw,null,[x+3,top-8,z1]);}
      break;}
    case "T":{ // a tower : glass , a setback on the tall ones , plant on the roof
      const tc=col(["#a9b8c9","#b9c1c9","#9fb0b8","#c0b9c4"][Math.floor(hh*4)]);
      const TW={uw:8*15,vh:16*14,u0};
      if(H>360){const sb=Math.round(H*0.62/14)*14;box("tower",x0,z0,x1,z1,KERB,KERB+sb,tc,TW);
        box("tower",x0+14,z0+14,x1-14,z1-14,KERB+sb,KERB+H,tc,{...TW,u0:u0+0.5,topColor:col("#4a4f57")});
        box("plain",x0,z0,x1,z1,KERB+sb,KERB+sb+2,col("#6a7078"),{walls:false});}
      else box("tower",x0,z0,x1,z1,KERB,KERB+H,tc,{...TW,topColor:col("#4a4f57")});
      const cx=(x0+x1)/2,cz=(z0+z1)/2;box("plain",cx-16,cz-13,cx+16,cz+13,KERB+H,KERB+H+14,col("#6d7178"));
      if(hh>0.5){box("plain",cx-1.5,cz-1.5,cx+1.5,cz+1.5,KERB+H+14,KERB+H+70,col("#888c92"));}
      break;}
    case "W":{ // a warehouse : ribbed walls , roller doors , roof lights
      const wc=col("#8e979e"),top=KERB+H;
      box("plain",x0,z0,x1,z1,KERB,top,wc,{topColor:col("#7a828a")});
      for(let x=x0+4;x<x1-2;x+=6)box("plain",x,z1,x+1.2,z1+0.6,KERB,top,col("#7c848b"),{top:false});
      for(let x=x0+15;x<x1-30;x+=50)box("plain",x,z0-0.5,x+26,z0,KERB,KERB+30,col("#5c636a"),{top:false});
      for(let x=x0+20;x<x1-20;x+=40)box("plain",x,(z0+z1)/2-7,x+18,(z0+z1)/2+7,top,top+2.5,col("#c5d6e0"));
      break;}
    case "X":{ // the police station
      const top=KERB+H;box("facade",x0,z0,x1,z1,KERB,top,col("#9aa6bd"),{uw:8*16,vh:8*14,u0,topColor:col("#3d4656")});
      sign("POLICE","#1f3b7a","#ffffff",(x0+x1)/2,top-14,z1+0.4,160,34,0);sign("POLICE","#1f3b7a","#ffffff",(x0+x1)/2,top-14,z0-0.4,160,34,Math.PI);
      box("plain",(x0+x1)/2-24,z0+30,(x0+x1)/2+24,z0+66,top,top+9,col("#4d566a"));
      break;}
    case "H":{ // the hospital
      const top=KERB+H;box("facade",x0,z0,x1,z1,KERB,top,col("#eef0f3"),{uw:8*16,vh:8*14,u0,topColor:col("#b9bdc4")});
      sign("HOSPITAL","#ffffff","#d33333",(x0+x1)/2,top-16,z1+0.4,220,36,0);sign("+","#d33333","#ffffff",(x0+x1)/2,top-18,z0-0.4,50,50,Math.PI,128,128);
      disc("plain",(x0+x1)/2,top+0.3,(z0+z1)/2,40,40,col("#5d6168"),24);
      break;}
  }
}
const signs=[];
function sign(text,bg,fg,x,y,z,w,h,rot,tw=512,th=128){const m=new THREE.Mesh(new THREE.PlaneGeometry(w,h),new THREE.MeshLambertMaterial({map:signTex(text,bg,fg,tw,th),emissive:0xffffff,emissiveIntensity:0}));
  m.material.emissiveMap=m.material.map;m.position.set(x,y,z);m.rotation.y=rot;scene.add(m);signs.push(m);}

// street lamps along both kerbs of every arterial , every 150 units , where there is pavement to stand on
function buildLamps(c){
  const pole=col("#3b3d40");
  const put=(x,z,dx,dz)=>{const cx=Math.floor(x/CELL),cz=Math.floor(z/CELL);if(cx<0||cz<0||cx>=GRID||cz>=GRID||!raised[cz*GRID+cx]||!clear(x,z,6))return;
    box("plain",x-0.5,z-0.5,x+0.5,z+0.5,KERB,KERB+22,pole);
    const hx=x+dx*5,hz=z+dz*5;box("plain",Math.min(x,hx)-0.3,Math.min(z,hz)-0.3,Math.max(x,hx)+0.3,Math.max(z,hz)+0.3,KERB+21,KERB+22,pole);
    box("lamp",hx-1.6,hz-1.6,hx+1.6,hz+1.6,KERB+20,KERB+21.6,pole);lamps.push([hx,KERB+19,hz]);};
  for(const [a,w] of c.cols){const xa=a*CELL-4,xb=(a+w)*CELL+4;for(let z=75;z<WORLD;z+=150){put(xa,z,1,0);put(xb,z+75,-1,0);}}
  for(const [a,w] of c.rows){const za=a*CELL-4,zb=(a+w)*CELL+4;for(let x=75;x<WORLD;x+=150){put(x+75,za,0,1);put(x,zb,0,-1);}}
}

function districtAt(x,y){for(const b of blockRects)if(x>=b.x0&&x<b.x1&&y>=b.z0&&y<b.z1)return b.k;return null;}
// on a street between blocks : the block nearest it
function districtNear(x,y){for(let r=0;r<=150;r+=25)for(const [dx,dy] of [[0,0],[1,0],[-1,0],[0,1],[0,-1],[1,1],[-1,-1],[1,-1],[-1,1]]){const k=districtAt(x+dx*r,y+dy*r);if(k)return k;}return null;}
function groundY(x,y){if(!raised)return 0;const cx=clamp(Math.floor(x/CELL),0,GRID-1),cy=clamp(Math.floor(y/CELL),0,GRID-1);return raised[cy*GRID+cx]?KERB:0;}
function buildMini(){
  const s=240,cv=document.createElement("canvas");cv.width=cv.height=s;const m=cv.getContext("2d"),k=s/WORLD;
  m.fillStyle="#2b2d33";m.fillRect(0,0,s,s);
  for(const b of blockRects){m.fillStyle=GROUND[b.k];m.fillRect(b.x0*k,b.z0*k,(b.x1-b.x0)*k,(b.z1-b.z0)*k);}
  for(const b of city.blocks){m.fillStyle="#2b2d33";const [c0,r0,c1,r1]=b.r;
    for(const [a,w] of b.sx)m.fillRect(a*CELL*k,r0*CELL*k,w*CELL*k,(r1-r0+1)*CELL*k);for(const [a,w] of b.sy)m.fillRect(c0*CELL*k,a*CELL*k,(c1-c0+1)*CELL*k,w*CELL*k);}
  m.fillStyle="#15161a";for(const r of solidRects)m.fillRect(r.x0*k,r.z0*k,Math.max(1,(r.x1-r.x0)*k),Math.max(1,(r.z1-r.z0)*k));
  mini=cv;
}

// ---------------------------------------------------------------- the job : a ring on the ground and a beam of light
const jobRing=new THREE.Mesh(new THREE.RingGeometry(188,200,96).rotateX(-Math.PI/2),
  new THREE.MeshBasicMaterial({color:0xffcf6b,transparent:true,opacity:0.5,depthWrite:false,fog:false}));
const jobDisc=new THREE.Mesh(new THREE.CircleGeometry(200,64).rotateX(-Math.PI/2),
  new THREE.MeshBasicMaterial({color:0xffb040,transparent:true,opacity:0.08,depthWrite:false}));
const jobBeam=new THREE.Mesh(new THREE.CylinderGeometry(22,40,900,24,1,true).translate(0,450,0),
  new THREE.MeshBasicMaterial({color:0xffc060,transparent:true,opacity:0.16,depthWrite:false,side:THREE.DoubleSide,blending:THREE.AdditiveBlending,fog:false}));
jobRing.renderOrder=jobDisc.renderOrder=jobBeam.renderOrder=2;
scene.add(jobRing,jobDisc,jobBeam);
// a run's drop-off : a green beam you can see over the rooftops , and a ring to pull into
const runRing=new THREE.Mesh(new THREE.RingGeometry(38,45,48).rotateX(-Math.PI/2),
  new THREE.MeshBasicMaterial({color:0x5dff8a,transparent:true,opacity:0.75,depthWrite:false,fog:false}));
const runBeam=new THREE.Mesh(new THREE.CylinderGeometry(8,14,700,16,1,true).translate(0,350,0),
  new THREE.MeshBasicMaterial({color:0x5dff8a,transparent:true,opacity:0.22,depthWrite:false,side:THREE.DoubleSide,blending:THREE.AdditiveBlending,fog:false}));
runRing.renderOrder=runBeam.renderOrder=2;runRing.visible=runBeam.visible=false;scene.add(runRing,runBeam);
// street races : a chequered beam over the start line ( and the finish ) , a yellow one over the next checkpoint , a ring to
// drive through , and faint rings over the checkpoints after it
const chequer=canvasTex(64,256,(g,w,h)=>{for(let y=0;y<h;y+=16)for(let x=0;x<w;x+=16){g.fillStyle=((x+y)/16)%2?"#111":"#f4f4f4";g.fillRect(x,y,16,16);}});
chequer.repeat.set(3,8);
const raceBeamChq=new THREE.Mesh(new THREE.CylinderGeometry(9,12,620,20,1,true).translate(0,310,0),
  new THREE.MeshBasicMaterial({map:chequer,transparent:true,opacity:0.55,depthWrite:false,side:THREE.DoubleSide,fog:false}));
const raceBeamCp=new THREE.Mesh(new THREE.CylinderGeometry(8,14,620,16,1,true).translate(0,310,0),
  new THREE.MeshBasicMaterial({color:0xffd84a,transparent:true,opacity:0.24,depthWrite:false,side:THREE.DoubleSide,blending:THREE.AdditiveBlending,fog:false}));
const raceRing=new THREE.Mesh(new THREE.RingGeometry(0.88,1,56).rotateX(-Math.PI/2),
  new THREE.MeshBasicMaterial({color:0xffffff,transparent:true,opacity:0.7,depthWrite:false,fog:false}));
const raceDots=[];for(let i=0;i<6;i++){const m=new THREE.Mesh(new THREE.RingGeometry(40,45,40).rotateX(-Math.PI/2),
  new THREE.MeshBasicMaterial({color:0xffd84a,transparent:true,opacity:0.22,depthWrite:false,fog:false}));m.visible=false;m.renderOrder=2;raceDots.push(m);scene.add(m);}
raceBeamChq.renderOrder=raceBeamCp.renderOrder=raceRing.renderOrder=2;raceBeamChq.visible=raceBeamCp.visible=raceRing.visible=false;scene.add(raceBeamChq,raceBeamCp,raceRing);
// Clean Slate : a spray booth over a side street , four posts , a pink roof , a striped pad , a sign each way
const shops=[];
const shopDark=new THREE.MeshLambertMaterial({color:0x2b2d33}),shopPink=new THREE.MeshLambertMaterial({color:0xff4fb8,emissive:0xff4fb8,emissiveIntensity:0.35});
const shopPad=new THREE.MeshLambertMaterial({map:canvasTex(128,128,(g,w,h)=>{g.fillStyle="#1d1d1d";g.fillRect(0,0,w,h);g.fillStyle="#f2c230";
  for(let i=-h;i<w;i+=32){g.beginPath();g.moveTo(i,0);g.lineTo(i+16,0);g.lineTo(i+16+h,h);g.lineTo(i+h,h);g.fill();}}),polygonOffset:true,polygonOffsetFactor:-3,polygonOffsetUnits:-3});
function buildShops(list){
  if(shops.length)return;
  for(const [x0,y0,x1,y1,vert] of list){
    const cx=(x0+x1)/2,cz=(y0+y1)/2,span=vert?x1-x0:y1-y0,len=vert?y1-y0:x1-x0,g=new THREE.Group();shops.push({x0,y0,x1,y1,cx,cz});
    const add=(geo,mat,x,y,z)=>{const m=new THREE.Mesh(geo,mat);m.position.set(x,y,z);m.castShadow=true;g.add(m);return m;};
    const post=new THREE.BoxGeometry(2.2,30,2.2).translate(0,15,0),a=span/2+3.5;
    for(const sx of [-1,1])for(const sz of [-1,1])add(post,shopDark,sx*a,0,sz*len*0.42);
    add(new THREE.BoxGeometry(span+9,2.4,len*0.95),shopPink,0,31.2,0);
    for(const sz of [-1,1])add(new THREE.BoxGeometry(span+9,3,2),shopDark,0,29,sz*len*0.42);
    const pad=new THREE.Mesh(new THREE.PlaneGeometry(span,len).rotateX(-Math.PI/2),shopPad);pad.position.y=0.22;pad.receiveShadow=true;g.add(pad);
    g.position.set(cx,0,cz);g.rotation.y=vert?0:Math.PI/2;scene.add(g);
    for(const f of [-1,1]){const o=len/2+1.5;
      if(vert)sign("CLEAN SLATE · $50 A STAR","#1b1020","#ff6fd0",cx,38,cz+f*o,span*0.95,7.5,f>0?0:Math.PI,768,96);
      else sign("CLEAN SLATE · $50 A STAR","#1b1020","#ff6fd0",cx+f*o,38,cz,span*0.95,7.5,f>0?Math.PI/2:-Math.PI/2,768,96);}
  }
}

// ---------------------------------------------------------------- people and cars
const PED={leg:new THREE.BoxGeometry(1.5,4.6,1.6).translate(0,-2.3,0),arm:new THREE.BoxGeometry(1.1,4.2,1.1).translate(0,-2.1,0),
  torso:new THREE.BoxGeometry(2.6,4.4,4.4),head:new THREE.SphereGeometry(1.55,10,8),hair:new THREE.SphereGeometry(1.62,10,6,0,Math.PI*2,0,Math.PI*0.5)};
const pedMat={pants:new THREE.MeshLambertMaterial({color:0x2b2d36}),hair:new THREE.MeshLambertMaterial({color:0x2a1d14}),
  jacket:JACKETS.map(c=>new THREE.MeshLambertMaterial({color:c})),skin:SKIN.map(c=>new THREE.MeshLambertMaterial({color:c}))};
const hustleRing=new THREE.TorusGeometry(5.5,0.35,6,32).rotateX(Math.PI/2);
const hustleMat=new THREE.MeshBasicMaterial({color:0x7dde6a,transparent:true,opacity:0.85});
function makePed(id,jacket){
  const g=new THREE.Group(),skin=pedMat.skin[(id>>>3)%SKIN.length];
  const hip=new THREE.Group();hip.position.y=4.6;g.add(hip);
  const l1=new THREE.Mesh(PED.leg,pedMat.pants),l2=new THREE.Mesh(PED.leg,pedMat.pants);l1.position.z=-0.95;l2.position.z=0.95;hip.add(l1,l2);
  const t=new THREE.Mesh(PED.torso,pedMat.jacket[jacket]);t.position.y=2.2;hip.add(t);
  const a1=new THREE.Mesh(PED.arm,pedMat.jacket[jacket]),a2=new THREE.Mesh(PED.arm,pedMat.jacket[jacket]);a1.position.set(0,4.2,-2.8);a2.position.set(0,4.2,2.8);hip.add(a1,a2);
  const hd=new THREE.Mesh(PED.head,skin);hd.position.y=6;const hr=new THREE.Mesh(PED.hair,pedMat.hair);hr.position.y=6.15;hip.add(hd,hr);
  const ring=new THREE.Mesh(hustleRing,hustleMat);ring.position.y=0.6;ring.visible=false;g.add(ring);
  for(const m of [l1,l2,t,a1,a2,hd])m.castShadow=true;
  g.userData={kind:"ped",jacket,l1,l2,a1,a2,ring};return g;
}
// Everybody else on foot is drawn together : one instanced mesh per body part ( legs , arms , torsos , heads , hair ,
// hustle rings ) , so a crowd of any size costs the same dozen draw calls , shadows included. Each frame every
// pedestrian in view writes its parts' matrices ( the same transforms makePed's groups would have ) and colours.
// Your own pedestrian keeps its own model ( makePed ). The meshes grow by doubling when a crowd outgrows them.
const crowdJacket=new THREE.MeshLambertMaterial({color:0xffffff}),crowdSkin=new THREE.MeshLambertMaterial({color:0xffffff});
const CROWD={cap:0,n:0,r:0,parts:null};
const cM=new THREE.Matrix4(),cH=new THREE.Matrix4(),cL=new THREE.Matrix4(),cW=new THREE.Matrix4(),cQ=new THREE.Quaternion(),cP=new THREE.Vector3(),cS=new THREE.Vector3(),cUp=new THREE.Vector3(0,1,0);
// only the people the camera can see ( last frame's camera , with room for their shadows at the edges )
const cFr=new THREE.Frustum(),cPV=new THREE.Matrix4(),cSph=new THREE.Sphere(new THREE.Vector3(),12);
function crowdBegin(want){
  CROWD.n=0;CROWD.r=0;
  cFr.setFromProjectionMatrix(cPV.multiplyMatrices(camera.projectionMatrix,camera.matrixWorldInverse));
  if(want<=CROWD.cap)return;
  if(CROWD.parts)for(const m of Object.values(CROWD.parts)){scene.remove(m);m.dispose();}
  let cap=Math.max(256,CROWD.cap);while(cap<want)cap*=2;CROWD.cap=cap;
  const mk=(geo,mat,per,shadow)=>{const m=new THREE.InstancedMesh(geo,mat,cap*per);m.count=0;m.frustumCulled=false;m.castShadow=shadow;scene.add(m);return m;};
  CROWD.parts={leg:mk(PED.leg,pedMat.pants,2,true),arm:mk(PED.arm,crowdJacket,2,true),torso:mk(PED.torso,crowdJacket,1,true),
    head:mk(PED.head,crowdSkin,1,true),hair:mk(PED.hair,pedMat.hair,1,false),ring:mk(hustleRing,hustleMat,1,false)};
}
function crowdPart(m,k,x,y,z,rz){cL.makeRotationZ(rz);cL.setPosition(x,y,z);cW.multiplyMatrices(cH,cL);m.setMatrixAt(k,cW);}
function crowdAdd(o,id,now){
  const P_=CROWD.parts,i=CROWD.n++,sc=0.2+0.8*Math.min(1,(now-o.born)/250);
  cP.set(o.x,o.gy,o.y);cQ.setFromAxisAngle(cUp,-o.ang);cS.set(sc,sc,sc);cM.compose(cP,cQ,cS);
  cH.makeTranslation(0,4.6,0).premultiply(cM);                          // the hip
  const sw=Math.sin(o.step)*Math.min(1,o.speed/60)*0.7;
  crowdPart(P_.leg,2*i,0,0,-0.95,sw);crowdPart(P_.leg,2*i+1,0,0,0.95,-sw);
  crowdPart(P_.arm,2*i,0,4.2,-2.8,-sw*0.8);crowdPart(P_.arm,2*i+1,0,4.2,2.8,sw*0.8);
  crowdPart(P_.torso,i,0,2.2,0,0);crowdPart(P_.head,i,0,6,0,0);crowdPart(P_.hair,i,0,6.15,0,0);
  const jc=pedMat.jacket[o.flags&7].color;P_.torso.setColorAt(i,jc);P_.arm.setColorAt(2*i,jc);P_.arm.setColorAt(2*i+1,jc);
  P_.head.setColorAt(i,pedMat.skin[(id>>>3)%SKIN.length].color);
  if(o.flags&8){cL.makeRotationY(now/200);cL.setPosition(0,0.6,0);cW.multiplyMatrices(cM,cL);P_.ring.setMatrixAt(CROWD.r++,cW);}
}
function crowdEnd(){
  const P_=CROWD.parts;if(!P_)return;const n=CROWD.n;
  P_.leg.count=P_.arm.count=2*n;P_.torso.count=P_.head.count=P_.hair.count=n;P_.ring.count=CROWD.r;
  for(const m of Object.values(P_)){if(m.count)m.instanceMatrix.needsUpdate=true;if(m.count&&m.instanceColor)m.instanceColor.needsUpdate=true;}
}
const carTemplates=[];
const glassMat=new THREE.MeshLambertMaterial({color:0x1d2834}),tyreMat=new THREE.MeshLambertMaterial({color:0x1a1a1a});
const headMat=new THREE.MeshLambertMaterial({color:0xfff6c8,emissive:0xfff6c8,emissiveIntensity:0.4}),tailMat=new THREE.MeshLambertMaterial({color:0xff3b2f,emissive:0xff2010,emissiveIntensity:0.5});
const wheelGeo=new THREE.CylinderGeometry(2.3,2.3,1.5,12).rotateX(Math.PI/2),hubGeo=new THREE.BoxGeometry(2.6,0.9,0.3),hubMat=new THREE.MeshLambertMaterial({color:0x9aa0a8});
// a car : the body ( a group , so it can lean into corners and dip under the brakes ) and four wheels that turn
// and roll on their own. Local +x is the front.
function carTemplate(model){
  if(carTemplates[model])return carTemplates[model];
  const [, , L, W, paint, Hh]=CARS[model],g=new THREE.Group(),bg=new THREE.Group(),body=new THREE.MeshLambertMaterial({color:paint});
  bg.name="body";g.add(bg);
  const add=(geo,mat,x,y,z,name)=>{const m=new THREE.Mesh(geo,mat);m.position.set(x,y,z);m.castShadow=true;if(name)m.name=name;bg.add(m);return m;};
  const lowH=Hh*0.42,clear=1.8;
  add(new THREE.BoxGeometry(L,lowH,W),body,0,clear+lowH/2,0);
  let cabL=L*0.5,cabX=-L*0.04;
  if(model===5){cabL=L*0.34;cabX=L*0.12;}           // the pickup : a short cab , an open bed behind it
  if(model===6||model===7||model===8){cabL=L*0.72;cabX=-L*0.08;}
  const cabH=Hh-clear-lowH;
  add(new THREE.BoxGeometry(cabL,cabH,W*0.88),glassMat,cabX,clear+lowH+cabH/2,0);
  add(new THREE.BoxGeometry(cabL*0.9,0.6,W*0.9),body,cabX,clear+lowH+cabH,0);
  if(model===5){add(new THREE.BoxGeometry(L*0.4,1.6,0.6),body,-L*0.28,clear+lowH+0.8,W/2-0.3);add(new THREE.BoxGeometry(L*0.4,1.6,0.6),body,-L*0.28,clear+lowH+0.8,-W/2+0.3);}
  if(model===8){add(new THREE.CylinderGeometry(2.4,2.4,1.2,12).rotateZ(Math.PI/2),tyreMat,-L/2-0.6,clear+lowH,0);add(new THREE.BoxGeometry(cabL*0.8,0.5,W*0.7),tyreMat,cabX,Hh+0.6,0);}
  for(const [sx,sz,nm] of [[1,1,"wFL"],[1,-1,"wFR"],[-1,1,"wRL"],[-1,-1,"wRR"]]){
    const piv=new THREE.Group();piv.name=nm;piv.position.set(sx*L*0.32,2.3,sz*(W/2-0.4));
    const w=new THREE.Mesh(wheelGeo,tyreMat);w.name="spin";w.castShadow=true;const hub=new THREE.Mesh(hubGeo,hubMat);hub.position.z=sz*0.68;w.add(hub);
    piv.add(w);g.add(piv);}
  add(new THREE.BoxGeometry(0.4,1.2,2),headMat,L/2,clear+lowH*0.6,W/2-1.6);add(new THREE.BoxGeometry(0.4,1.2,2),headMat,L/2,clear+lowH*0.6,-W/2+1.6);
  add(new THREE.BoxGeometry(0.4,1,2),tailMat,-L/2,clear+lowH*0.6,W/2-1.6,"tail");add(new THREE.BoxGeometry(0.4,1,2),tailMat,-L/2,clear+lowH*0.6,-W/2+1.6,"tail");
  carTemplates[model]=g;return g;
}
function carData(g,model){const wheels=["wFL","wFR","wRL","wRR"].map(n=>g.getObjectByName(n));
  g.userData={kind:"car",model,L:CARS[model][2],W:CARS[model][3],body:g.getObjectByName("body"),wheels,spins:wheels.map(w=>w.children[0]),roll:0,pitch:0};return g;}
function makeCar(model){return carData(carTemplate(model).clone(),model);}
// the police : the Sedan in white , a black band , a light bar that flashes red and blue ( one pair of materials
// for every police car , so they flash together )
const copWhite=new THREE.MeshLambertMaterial({color:0xf0f0ee}),copBlack=new THREE.MeshLambertMaterial({color:0x14171d});
const copRed=new THREE.MeshBasicMaterial({color:0xff2020}),copBlue=new THREE.MeshBasicMaterial({color:0x2a5cff});
let copTpl=null;
function makeCopCar(){
  if(!copTpl){const base=carTemplate(3),paint=base.getObjectByName("body").children[0].material;copTpl=base.clone();
    copTpl.traverse(m=>{if(m.isMesh&&m.material===paint)m.material=copWhite;});
    const [, , L, W, , Hh]=CARS[3],bg=copTpl.getObjectByName("body"),bar=new THREE.BoxGeometry(2.4,1.1,3);
    for(const [mat,z] of [[copRed,1.7],[copBlue,-1.7]]){const m=new THREE.Mesh(bar,mat);m.position.set(-L*0.04,Hh+0.9,z);bg.add(m);}
    const band=new THREE.Mesh(new THREE.BoxGeometry(L*0.62,1.2,W+0.12),copBlack);band.position.set(0,1.8+Hh*0.21,0);bg.add(band);}
  return carData(copTpl.clone(),3);
}
// Every car but your own is drawn together too ( the fleet ). Each model's body is baked into one geometry per
// material ( paint , glass , lamps , trim ) and drawn as one instanced mesh each ; the wheels and hubs of every car
// of every model are two more , four instances a car. So traffic costs about 40 draw calls however much of it
// there is , instead of 17 a car. Each car keeps its roll , pitch , steering and wheel spin ( on o , not on a model ).
const FLEET={keys:[],kinds:new Map(),wheel:null,hub:null,cap:0,w:0,n:0};
const fSph=new THREE.Sphere(new THREE.Vector3(),20),fE=new THREE.Euler(),fB=new THREE.Matrix4();
function bakeGeo(list){ // [geometry already in body space] -> one geometry ( positions and normals : the car paints need no uv )
  let nv=0,ni=0;for(const g of list){nv+=g.attributes.position.count;ni+=g.index?g.index.count:g.attributes.position.count;}
  const pos=new Float32Array(nv*3),nor=new Float32Array(nv*3),idx=new Uint32Array(ni);let v=0,k=0;
  for(const g of list){const n=g.attributes.position.count;pos.set(g.attributes.position.array,v*3);nor.set(g.attributes.normal.array,v*3);
    if(g.index)for(const i of g.index.array)idx[k++]=v+i;else for(let i=0;i<n;i++)idx[k++]=v+i;v+=n;g.dispose();}
  const out=new THREE.BufferGeometry();out.setAttribute("position",new THREE.BufferAttribute(pos,3));out.setAttribute("normal",new THREE.BufferAttribute(nor,3));
  out.setIndex(new THREE.BufferAttribute(idx,1));out.computeBoundingSphere();return out;
}
function fleetMesh(geo,mat,cap){const m=new THREE.InstancedMesh(geo,mat,cap);m.count=0;m.visible=false;m.frustumCulled=false;m.castShadow=true;scene.add(m);return m;}
function fleetKind(key){ // "cop" or the model number
  let k=FLEET.kinds.get(key);if(k)return k;
  const tpl=key==="cop"?(makeCopCar(),copTpl):carTemplate(key),model=key==="cop"?3:key;
  tpl.updateMatrixWorld(true);const byMat=new Map();
  tpl.getObjectByName("body").traverse(m=>{if(!m.isMesh)return;let l=byMat.get(m.material);if(!l)byMat.set(m.material,l=[]);l.push(m.geometry.clone().applyMatrix4(m.matrixWorld));});
  const [, , L, W]=CARS[model];
  k={L,W,r:Math.hypot(L,W)/2+6,pivots:["wFL","wFR","wRL","wRR"].map(n=>tpl.getObjectByName(n).position.clone()),cap:0,n:0,
    parts:[...byMat].map(([mat,l])=>({geo:bakeGeo(l),mat,m:null}))};
  FLEET.kinds.set(key,k);FLEET.keys.push(k);return k;
}
function fleetBegin(){FLEET.w=0;FLEET.n=0;for(const k of FLEET.keys)k.n=0;}
function fleetGrow(k){ // a model's meshes , and the shared wheels , double when the traffic outgrows them
  if(k.n>=k.cap){const cap=Math.max(16,k.cap*2);
    for(const p of k.parts){const m=fleetMesh(p.geo,p.mat,cap);if(p.m){m.instanceMatrix.array.set(p.m.instanceMatrix.array);scene.remove(p.m);p.m.dispose();}p.m=m;}k.cap=cap;}
  if(FLEET.w+4>FLEET.cap){const cap=Math.max(256,FLEET.cap*2),w=fleetMesh(wheelGeo,tyreMat,cap),h=fleetMesh(hubGeo,hubMat,cap);
    if(FLEET.wheel){w.instanceMatrix.array.set(FLEET.wheel.instanceMatrix.array);h.instanceMatrix.array.set(FLEET.hub.instanceMatrix.array);
      for(const m of [FLEET.wheel,FLEET.hub]){scene.remove(m);m.dispose();}}
    FLEET.wheel=w;FLEET.hub=h;FLEET.cap=cap;}
}
function fleetAdd(o,now,dt){
  const k=fleetKind(o.cop?"cop":(o.flags&7)+1);
  // the same motion placeObj gives a car of its own : wheels roll , fronts steer , the body leans and dips
  const v=o.speed,yr=o.yawRate||0;o.spin=((o.spin||0)-v*dt/2.3)%(Math.PI*2);
  const kk=1-Math.exp(-dt*6);o.roll=(o.roll||0)+(clamp(-yr*Math.abs(v)*0.0011,-0.09,0.09)-(o.roll||0))*kk;o.pitch=(o.pitch||0)*(1-kk);
  fSph.center.set(o.x,4,o.y);fSph.radius=k.r;if(!cFr.intersectsSphere(fSph))return;
  fleetGrow(k);const i=k.n++,sc=0.2+0.8*Math.min(1,(now-o.born)/250);FLEET.n++;
  cP.set(o.x,0,o.y);cQ.setFromAxisAngle(cUp,-o.ang);cS.set(sc,sc,sc);cM.compose(cP,cQ,cS);
  fE.set(o.roll,0,o.pitch);fB.makeRotationFromEuler(fE).premultiply(cM);
  for(const p of k.parts)p.m.setMatrixAt(i,fB);
  const steer=clamp(yr*0.3,-0.5,0.5);
  for(let w=0;w<4;w++){const pv=k.pivots[w],sz=w&1?-1:1;
    cL.makeRotationY(w<2?-steer:0);cL.setPosition(pv);cW.multiplyMatrices(cM,cL);
    cL.makeRotationZ(o.spin);cH.multiplyMatrices(cW,cL);FLEET.wheel.setMatrixAt(FLEET.w,cH);
    cL.makeTranslation(0,0,sz*0.68);cW.multiplyMatrices(cH,cL);FLEET.hub.setMatrixAt(FLEET.w,cW);FLEET.w++;}
}
function fleetEnd(){
  for(const k of FLEET.keys)for(const p of k.parts){if(!p.m)continue;p.m.count=k.n;p.m.visible=k.n>0;if(k.n)p.m.instanceMatrix.needsUpdate=true;}
  for(const m of [FLEET.wheel,FLEET.hub]){if(!m)continue;m.count=FLEET.w;m.visible=FLEET.w>0;if(FLEET.w)m.instanceMatrix.needsUpdate=true;}
}

// ---------------------------------------------------------------- the armoured van , and the lockups
// The server runs the van ( src/game.c : the armoured van ) : where it goes , what hits it , when it breaks. This draws
// it , a beam over it you can see across the city , its armour , and the bags it spills. Lockups are garage doors on
// buildings round the city : K puts your cash in one , L takes it out.
const S_VAN=0xBF,S_VANPOS=0xC0,C_STASH=0xC1,S_STASH=0xC2,S_LOCKUPS=0xC3;
const VAN_OUT=1,VAN_CRACKED=2,VAN_SAFE=3,LOCKUP_R=35,VAN_L=30,VAN_W=12.5;
// carjacking : F on foot , beside a car going 50 units/s or less
const C_JACK=0xC4,S_JACK=0xC5,JACK_R=24,JACK_SLOW=50;
// off the asphalt a car's top speed is this share of its own : the Pickup and the SUV mind it less , the Off-roader hardly
const OFFROAD=[0.6,0.6,0.6,0.6,0.6,0.75,0.6,0.75,0.95];let jackTarget=0,jackHeading=null;
let van=null,vanEnt=null,stash=0,nearLockup=null;const lockups=[];
const vanSteel=new THREE.MeshLambertMaterial({color:0x5b6673}),vanDark=new THREE.MeshLambertMaterial({color:0x22272f});
const vanAmber=new THREE.MeshBasicMaterial({color:0xffa000}),vanInside=new THREE.MeshLambertMaterial({color:0x3a2a12,emissive:0xffc040,emissiveIntensity:0.35});
const vanSideTex=canvasTex(512,160,(g,w,h)=>{g.fillStyle="#5b6673";g.fillRect(0,0,w,h);g.strokeStyle="#47515c";g.lineWidth=4;
  for(let x=0;x<w;x+=85)g.strokeRect(x+3,5,79,h-10);g.fillStyle="#1d4f8f";g.fillRect(0,h*0.4,w,h*0.26);
  g.fillStyle="#fff";g.font=`900 ${h*0.17|0}px system-ui,sans-serif`;g.textAlign="center";g.textBaseline="middle";g.fillText("CASH IN TRANSIT · ARMOURED",w/2,h*0.535);});
const vanSide=new THREE.MeshLambertMaterial({map:vanSideTex});
let vanTpl=null;
// a big square van : the armoured box , the cab with its windscreen , six wheels , amber beacons , two back doors
// that swing open when the armour gives. Local +x is the front , like the cars.
function makeVan(){
  if(!vanTpl){const g=new THREE.Group(),bg=new THREE.Group();bg.name="body";g.add(bg);
    const add=(geo,mat,x,y,z,p=bg)=>{const m=new THREE.Mesh(geo,mat);m.position.set(x,y,z);m.castShadow=true;p.add(m);return m;};
    const boxL=VAN_L*0.68,boxX=-VAN_L/2+boxL/2,cabL=VAN_L-boxL,cabX=VAN_L/2-cabL/2;
    add(new THREE.BoxGeometry(VAN_L,2.4,VAN_W-0.6),vanDark,0,3.2,0);
    add(new THREE.BoxGeometry(boxL,11.5,VAN_W),[vanSteel,vanSteel,vanSteel,vanDark,vanSide,vanSide],boxX,4.4+5.75,0);
    add(new THREE.BoxGeometry(boxL+0.6,0.8,VAN_W+0.6),vanDark,boxX,16.3,0);
    add(new THREE.BoxGeometry(cabL,6,VAN_W-0.4),vanSteel,cabX,4.4+3,0);
    add(new THREE.BoxGeometry(cabL*0.8,4,VAN_W-0.8),glassMat,cabX-0.6,4.4+6+2,0);
    add(new THREE.BoxGeometry(cabL*0.86,0.7,VAN_W-0.4),vanSteel,cabX-0.6,4.4+10.3,0);
    add(new THREE.BoxGeometry(1.2,2.6,VAN_W-1),vanDark,VAN_L/2+0.4,4.6,0);                       // the ram bar
    for(const z of [VAN_W/2-1.6,-VAN_W/2+1.6]){add(new THREE.BoxGeometry(0.4,1.4,2.2),headMat,VAN_L/2,6.2,z);add(new THREE.BoxGeometry(0.4,1.2,2),tailMat,-VAN_L/2,6,z);}
    for(const z of [2.4,-2.4])add(new THREE.BoxGeometry(1.6,1.2,1.6),vanAmber,cabX-1,4.4+11.3,z,bg).name="beacon";
    add(new THREE.BoxGeometry(0.4,10,VAN_W-1.4),vanInside,-VAN_L/2+0.9,4.4+5.5,0);              // what's inside , once it's open
    for(const sz of [1,-1]){const h=new THREE.Group();h.name=sz>0?"doorL":"doorR";h.position.set(-VAN_L/2-0.2,4.4,sz*(VAN_W/2-0.1));bg.add(h);
      add(new THREE.BoxGeometry(0.5,11,VAN_W/2-0.2),vanSteel,0,5.6,-sz*(VAN_W/4-0.05),h);}
    for(const [x,nm] of [[VAN_L*0.32,"f"],[-VAN_L*0.16,"m"],[-VAN_L*0.34,"r"]])for(const sz of [1,-1]){
      const w=new THREE.Mesh(wheelGeo,tyreMat);w.scale.set(1.35,1.35,1.3);w.position.set(x,3.1,sz*(VAN_W/2-0.6));w.name="spin";w.castShadow=true;g.add(w);}
    vanTpl=g;}
  const g=vanTpl.clone();
  g.userData={kind:"van",body:g.getObjectByName("body"),doors:[g.getObjectByName("doorL"),g.getObjectByName("doorR")],spins:[],open:0,shake:0};
  g.traverse(m=>{if(m.name==="spin")g.userData.spins.push(m);});
  return g;
}
// a blue beam over the van while it's out , gold over the wreck while its cash is on the street
const vanBeam=new THREE.Mesh(new THREE.CylinderGeometry(10,16,800,20,1,true).translate(0,400,0),
  new THREE.MeshBasicMaterial({color:0x4da3ff,transparent:true,opacity:0.3,depthWrite:false,side:THREE.DoubleSide,blending:THREE.AdditiveBlending}));
vanBeam.visible=false;scene.add(vanBeam);
// a bag out of the van : a dark canvas sack , its dye pack glowing red through it
const hotCashMat=new THREE.MeshLambertMaterial({color:0x2c4f2a,emissive:0xff1a0a,emissiveIntensity:0.2}),hotCashGeo=new THREE.BoxGeometry(4.2,3.4,3.4);
const lockDoorTex=canvasTex(256,192,(g,w,h)=>{g.fillStyle="#7d8790";g.fillRect(0,0,w,h);g.fillStyle="#5f6870";for(let y=6;y<h;y+=12)g.fillRect(0,y,w,4);
  g.fillStyle="#1f6f5a";g.fillRect(w*0.15,h*0.12,w*0.7,h*0.24);g.fillStyle="#eafff6";g.font=`900 ${h*0.17|0}px system-ui,sans-serif`;g.textAlign="center";g.textBaseline="middle";
  g.fillText("LOCKUP",w/2,h*0.245);g.fillStyle="#2c3238";g.fillRect(w*0.44,h*0.82,w*0.12,h*0.06);});
const lockDoorMat=new THREE.MeshLambertMaterial({map:lockDoorTex,emissive:0x0d3a2c,emissiveIntensity:0.4});
const lockLampMat=new THREE.MeshBasicMaterial({color:0x4dffb0});
const lockPad=new THREE.MeshBasicMaterial({color:0x4dffb0,transparent:true,opacity:0.35,depthWrite:false});
function buildLockups(list){
  if(lockups.length)return;
  for(const [x,y] of list){
    // which way the street is : the door goes on the building behind , facing it
    let fx=0,fz=1;const cx=Math.floor(x/CELL),cz=Math.floor(y/CELL);
    for(const [dx,dz] of [[1,0],[-1,0],[0,1],[0,-1]]){const nx=cx+dx,nz=cz+dz;if(terr&&nx>=0&&nz>=0&&nx<GRID&&nz<GRID&&(terr[nz*GRID+nx]&2)&&terr[(cz-dz)*GRID+(cx-dx)]===0){fx=dx;fz=dz;break;}}
    const rot=Math.atan2(fx,fz),bx=x-fx*(CELL/2-0.4),bz=y-fz*(CELL/2-0.4),gy=groundY(x,y);
    const door=new THREE.Mesh(new THREE.PlaneGeometry(21,15.5),lockDoorMat);door.position.set(bx,gy+7.75,bz);door.rotation.y=rot;scene.add(door);
    const lamp=new THREE.Mesh(new THREE.BoxGeometry(2.4,1.2,1.2),lockLampMat);lamp.position.set(bx+fx*0.8,gy+17,bz+fz*0.8);lamp.rotation.y=rot;scene.add(lamp);
    const pad=new THREE.Mesh(new THREE.RingGeometry(LOCKUP_R-3,LOCKUP_R,40).rotateX(-Math.PI/2),lockPad);pad.position.set(x,gy+0.35,y);scene.add(pad);
    lockups.push({x,y,pad});}
}
function stashMove(dir){ // 1 in , 0 out
  if(!nearLockup){say("Find a lockup first: the green doors on the map.",2200);return;}
  send(frame(C_STASH,[["u8",dir]]));}
function onVan(dv,p){
  const st=dv.getUint8(p),no=dv.getUint32(p+1,true),fx=dv.getFloat32(p+5,true),fy=dv.getFloat32(p+9,true),tx=dv.getFloat32(p+13,true),ty=dv.getFloat32(p+17,true),
    hpMax=dv.getUint16(p+21,true),loot=dv.getUint32(p+23,true),due=dv.getUint32(p+27,true),depart=dv.getUint32(p+31,true),by=dv.getUint32(p+35,true),[nm]=rstr(dv,p+39);
  const fresh=!van||van.no!==no;
  if(st===VAN_OUT){
    van={st,no,from:[fx,fy],to:[tx,ty],hpMax,hp:van&&!fresh?van.hp:hpMax,loot,due,depart,kind:districtNear(fx,fy),toKind:districtNear(tx,ty)};
    if(!vanEnt||fresh){vanEnt=ent(fx,fy,0);vanEnt.heading=Math.atan2(ty-fy,tx-fx);vanEnt.ang=vanEnt.heading;vanEnt.seen=performance.now();}
    if(fresh){const w=van.kind?KIND_NAME[van.kind]:"the city",t=van.toKind?KIND_NAME[van.toKind]:"across town";
      feed("🚚 An armoured van is loading in "+w+" with $"+loot.toLocaleString()+". It leaves for "+t+" in "+Math.max(0,Math.round((depart-tick)/20))+" s.");
      say("An armoured van is loading in "+w+". Follow the blue beam. Its armour gives at "+hpMax+".",4200);play("ui",0.6,0.8);}
  }else if(st===VAN_CRACKED){
    if(!van)van={no,from:[fx,fy],to:[tx,ty],hpMax,loot,due,depart};
    const was=van.st;van.st=st;van.hp=0;van.by=by;van.byName=nm;van.loot=loot;
    if(was!==VAN_CRACKED&&vanEnt){burst(vanEnt.x,vanEnt.y,"#ffd54a",70);burst(vanEnt.x,vanEnt.y,"#ffffff",40);thud(1);
      const d=Math.hypot(vanEnt.x-me.x,vanEnt.y-me.y);shake=Math.max(shake,clamp(1-d/300,0,0.9));
      if(by===myId){big("YOU CRACKED IT","$"+loot.toLocaleString()+" all over the street · every bag's got a dye pack in it","#ffd54a",3400);play("pickup",0.9);}
      else if(d<450)big("THE VAN'S OPEN",(nm||"somebody")+" cracked it · grab a bag , if you can take the heat","#ffd54a",3000);}
  }else{
    if(st===VAN_SAFE&&van&&van.st===VAN_OUT&&vanEnt&&Math.hypot(vanEnt.x-me.x,vanEnt.y-me.y)<600)say("The armoured van got through.",2400);
    van=null;
  }
}
function onVanPos(dv,p){
  const x=dv.getFloat32(p,true),y=dv.getFloat32(p+4,true),h=dv.getUint8(p+8)/256*Math.PI*2,hp=dv.getUint16(p+9,true),now=performance.now();
  if(!vanEnt){vanEnt=ent(x,y,0);vanEnt.ang=h;}
  else setTarget(vanEnt,x,y,now);
  vanEnt.heading=h;vanEnt.seen=now;vanEnt.flags=0x80;
  if(van){const was=van.hp??hp;van.hp=hp;
    if(hp<was&&van.st===VAN_OUT){const d=Math.hypot(x-me.x,y-me.y);burst(x,y,"#ffe28a",6);if(vanEnt.obj)vanEnt.obj.userData.shake=1;
      if(d<200)noiseHit(1.8,6500,0.06,0.25*clamp(1-d/200,0.2,1));}}
}
function onStash(dv,p){const s=dv.getUint32(p,true),moved=dv.getUint32(p+4,true),why=dv.getUint8(p+8);stash=s;
  if(why===1){big("STASHED","$"+moved.toLocaleString()+" in the lockup · no bust and no knockout can touch it","#4dffb0",2800);play("cash",0.6,0.8);noiseHit(0.5,900,0.4,0.4);}
  else if(why===2){say("You took $"+moved.toLocaleString()+" out of the lockup.",2400);play("cash",0.7);}
  else if(why===3)say("Dale took $"+moved.toLocaleString()+" out of your lockup.",2600);
  updateHud();}
function stepVan(now,dt){
  if(!van&&vanEnt){if(vanEnt.obj)scene.remove(vanEnt.obj);if(vanEnt.el)vanEnt.el.remove();vanEnt=null;}
  vanBeam.visible=!!(van&&vanEnt);
  if(!vanEnt)return;
  advance(vanEnt,now,dt);if(vanEnt.speed<3)vanEnt.ang=lerpAng(vanEnt.ang,vanEnt.heading,1-Math.exp(-dt*4));
  if(!vanEnt.obj){vanEnt.obj=makeVan();scene.add(vanEnt.obj);}
  const o=vanEnt.obj,u=o.userData,open=van&&van.st===VAN_CRACKED;
  o.position.set(vanEnt.x,0,vanEnt.y);o.rotation.y=-vanEnt.ang;
  for(const w of u.spins)w.rotation.z-=vanEnt.speed*dt/3.1;
  u.open+=((open?1:0)-u.open)*(1-Math.exp(-dt*3));u.doors[0].rotation.y=-u.open*1.9;u.doors[1].rotation.y=u.open*1.9;
  u.shake*=Math.exp(-dt*12);u.body.rotation.x=(Math.random()-.5)*0.05*u.shake;u.body.position.y=open?-0.8:0;
  const ph=Math.floor(now/260)%2;vanAmber.color.setHex(open?0x3a2000:ph?0xffa000:0x4a2a00);
  vanBeam.position.set(vanEnt.x,0,vanEnt.y);vanBeam.material.color.setHex(open?0xffc83a:0x4da3ff);
  const d=Math.hypot(vanEnt.x-me.x,vanEnt.y-me.y);vanBeam.material.opacity=(open?0.32:0.26)*clamp((d-50)/250,0.2,1)+0.05*Math.sin(now/300);
  // smoke once the armour's half gone , and plenty from the wreck
  const hp=van?van.hp??van.hpMax:0;
  if((open||(van&&hp<van.hpMax/2))&&Math.random()<(open?0.5:0.25))puff(vanEnt.x+Math.cos(vanEnt.ang)*VAN_L*0.4,vanEnt.y+Math.sin(vanEnt.ang)*VAN_L*0.4,0,0);
  // its label : what it is , its armour , and while it loads how long it has
  if(!vanEnt.el){vanEnt.el=document.createElement("div");vanEnt.el.className="lb van";$("labels").appendChild(vanEnt.el);vanEnt.html="";}
  tmpV.set(vanEnt.x,20,vanEnt.y).project(camera);const cd=Math.hypot(camera.position.x-vanEnt.x,camera.position.z-vanEnt.y);
  if(tmpV.z>1||tmpV.z<-1||cd>600||!van){vanEnt.el.style.display="none";return;}
  vanEnt.el.style.display="block";
  const loading=van.st===VAN_OUT&&tick<van.depart,pct=Math.round(100*hp/van.hpMax);
  const html=open?`<span class="mk score">$$$</span>THE VAN'S OPEN`:`ARMOURED VAN${loading?" · loading":""}<span class="hp vhp"><i style="width:${pct}%;background:${loading?"#7fa7d8":hpColor(pct)}"></i></span>`;
  if(html!==vanEnt.html){vanEnt.el.innerHTML=html;vanEnt.html=html;}
  vanEnt.el.style.transform=`translate(${(tmpV.x*0.5+0.5)*innerWidth}px,${(-tmpV.y*0.5+0.5)*innerHeight}px) translate(-50%,-100%) scale(${clamp(120/cd,0.6,1.3)})`;
}
function onJack(what,id,carNow,carBefore){
  const nm=names.get(id)||"somebody",o=others.get(id),car=c=>c&&CARS[c]?"the "+CARS[c][0]:"nothing";
  if(what===1){if(o)jackHeading=o.ang;play("door",0.9,1.25);thud(0.5);
    big("CARJACKED",`you pulled ${nm} out of ${car(carNow)}. Drive. They know your face`+(carBefore?`, and they've got your ${CARS[carBefore][0]}`:"")+".","#ffcf6b",3200);}
  else{play("punch",0.8,0.9);thud(0.7);
    big("CARJACKED",`${nm} dragged you out and took ${car(carBefore)}`+(carNow?`. They left you their ${CARS[carNow][0]}`:"")+". Press T to tip the police off.","#ff4d4d",4200);}}
// who F would pull out : the nearest car within reach , on foot ( the server judges the rest )
function updateJack(){
  const el=$("jack");jackTarget=0;
  if((!joined&&!VIEW)||layer!==0){el.style.display="none";return;}
  let bd=JACK_R,best=null,bid=0;for(const [id,o] of others){if(o.cop||!(o.flags&0x80))continue;const d=Math.hypot(o.x-me.x,o.y-me.y);if(d<bd){bd=d;best=o;bid=id;}}
  if(!best){el.style.display="none";return;}
  jackTarget=bid;el.style.display="block";
  const fast=(best.spd||0)>JACK_SLOW,road=allows(me.x,me.y,1);
  const t=fast?"<span style='color:#ff8a6b'>too fast to get the door open</span>":!road?"step onto the road beside it":`<b>F</b> drag ${esc(names.get(bid)||"them")} out of the ${CARS[(best.flags&7)+1]?CARS[(best.flags&7)+1][0]:"car"}`;
  if(el.dataset.t!==t){el.dataset.t=t;$("jacktxt").innerHTML=t;}}
function updateVanHud(now){
  const el=$("van");
  nearLockup=null;for(const l of lockups){const d=Math.hypot(l.x-me.x,l.y-me.y);if(d<=LOCKUP_R){nearLockup=l;}l.pad.material.opacity=0.25+0.15*Math.sin(now/300);}
  const lk=$("lock");
  if(nearLockup&&joined){lk.style.display="block";const hot=stars(me.flags)>0&&stars(me.flags)<=5;
    const t=(cash>0?(hot?"<span style='color:#ff8a6b'>not with stars on you</span>":`<b>K</b> put $${cash.toLocaleString()} away`):"nothing on you to put away")+(stash>0?` · <b>L</b> take $${stash.toLocaleString()} out`:"");
    if(lk.dataset.t!==t){lk.dataset.t=t;$("locktxt").innerHTML=t;}}
  else lk.style.display="none";
  if(!van||!vanEnt){el.style.display="none";return;}
  el.style.display="flex";
  const dx=vanEnt.x-me.x,dy=vanEnt.y-me.y,d=Math.hypot(dx,dy),clock=s=>Math.floor(s/60)+":"+String(Math.floor(s%60)).padStart(2,"0");
  let t,txt;const hp=van.hp??van.hpMax;
  if(van.st===VAN_CRACKED){t="the van's open";txt=`$${van.loot.toLocaleString()} on the street · every bag's a dye pack: heat · ${Math.round(d).toLocaleString()} units ${compass(dx,dy)}`;}
  else if(tick<van.depart){t="armoured van · loading";txt=`in ${van.kind?KIND_NAME[van.kind]:"the city"} · pulls out in <b>${clock((van.depart-tick)/20)}</b> · $${van.loot.toLocaleString()} inside · ${Math.round(d).toLocaleString()} units ${compass(dx,dy)}`;}
  else{t="armoured van";txt=`armour <b style="color:${hpColor(100*hp/van.hpMax)}">${Math.round(100*hp/van.hpMax)}%</b> · to ${van.toKind?KIND_NAME[van.toKind]:"across town"} · ${Math.round(d).toLocaleString()} units ${compass(dx,dy)} · <span style="color:#b8b2a3">${clock(Math.max(0,(van.due-tick)/20))}</span>`;}
  if(el.dataset.t!==t+txt){el.dataset.t=t+txt;$("vant").textContent=t;$("vantxt").innerHTML=txt;}
  $("vanarrow").style.transform=`rotate(${angDiff(Math.atan2(dy,dx),camMode==="top"?-Math.PI/2:camYaw)}rad)`;
}

// ---------------------------------------------------------------- state
let ws=null,myId=0,balance=0n,cash=0,heat=0,myCar=0,layer=0,tick=0;
function ent(x,y,f){const now=performance.now();return {x,y,px:x,py:y,tx:x,ty:y,t0:now,dur:50,flags:f,ang:0,step:0,speed:0,born:now,seen:now,obj:null,el:null,bubble:"",bubbleUntil:0};}
const me=ent(5000,5000,0);
const others=new Map();
const names=new Map();
let hot={x:5000,y:5000,r:200},jobKind=null,run=null,chase=null,race=null,racer=null;
const cops=new Map();     // the police cars near you : id -> an entity like everyone else's
let moveSeq=1,useSeq=1,layerSeq=1,lastUseAt=0,showMap=false,joined=false;
function setTarget(o,x,y,now){
  if(Math.hypot(x-o.x,y-o.y)>80){o.x=o.px=o.tx=x;o.y=o.py=o.ty=y;o.t0=now;return;}
  o.dur=clamp(now-o.t0,40,260);o.px=o.x;o.py=o.y;o.tx=x;o.ty=y;o.t0=now;
}
function advance(o,now,dt){
  const k=Math.min(1,(now-o.t0)/o.dur);let nx=o.px+(o.tx-o.px)*k,ny=o.py+(o.ty-o.py)*k;
  // a car that eases its throttle moves 5 , 0 , 5 , 0 units a tick : smooth that out rather than show it shudder
  if(o.flags&0x80){const f=1-Math.exp(-dt*10);nx=o.x+(nx-o.x)*f;ny=o.y+(ny-o.y)*f;}
  const dx=nx-o.x,dy=ny-o.y,d=Math.hypot(dx,dy),a0=o.ang;
  o.speed=o.speed*0.8+(dt>0?d/dt:0)*0.2;
  if(d>0.02){o.ang=lerpAng(o.ang,Math.atan2(dy,dx),1-Math.exp(-dt*((o.flags&0x80)?6:14)));o.step+=d*0.32;}
  o.yawRate=(o.yawRate||0)*0.85+(dt>0?angDiff(o.ang,a0)/dt:0)*0.15;
  o.x=nx;o.y=ny;
}

// ---------------------------------------------------------------- your own player , predicted
// The server decides where you are. This runs its very movement rule ( docs/CORE.md , in f32 , over the terrain
// map rebuilt from city.json ) from the last position it confirmed over the moves it hasn't confirmed yet , so
// your own player answers the keys at once instead of a round trip later. When it's wrong the server wins.
const f32=Math.fround,F32_EPS=f32(1e-6);
function cellOf(v){const c=Math.trunc(f32(v/CELL));return c<0?0:c>GRID-1?GRID-1:c;}
// a car ( layer 1 ) goes anywhere you can walk ; terr itself keeps asphalt ( 3 ) apart from lawns , pavement and sand
// ( 1 ) , for drawing them and for how a car handles off the road
function allows(x,y,l){const t=terr[cellOf(y)*GRID+cellOf(x)];return l===1?(t!==0)|0:(t>>l)&1;}
// The armoured van is solid. The server moves players by the core rule alone , which knows only the terrain map ,
// so it's your own client that won't drive or walk you into it , as it won't through a wall. A step is refused
// if it ends inside the van's box ( grown by r ) and deeper than you were : so you can always back out , even when
// it's the van that drove into you.
function vanDepth(x,y,r){if(!vanEnt||!van)return -1e9;const c=Math.cos(vanEnt.ang),s=Math.sin(vanEnt.ang),dx=x-vanEnt.x,dy=y-vanEnt.y;
  return Math.min(VAN_L/2+r-Math.abs(dx*c+dy*s),VAN_W/2+r-Math.abs(-dx*s+dy*c));}
function vanBlocks(x,y,dx,dy,r){const b=vanDepth(x+dx*5,y+dy*5,r);return b>0&&b>=vanDepth(x,y,r)-0.01;}
function normDir(dx,dy){dx=f32(dx);dy=f32(dy);const len=f32(Math.sqrt(f32(f32(dx*dx)+f32(dy*dy))));
  return len>F32_EPS&&isFinite(len)?[f32(dx/len),f32(dy/len)]:[0,0];}
// one tick of the movement rule into out : 0 moved , 1 slid along a wall , 2 stopped dead
function step1(x,y,dx,dy,l,out){
  out[0]=x;out[1]=y;if(dx===0&&dy===0)return 0;
  let tx=f32(x+f32(dx*5)),ty=f32(y+f32(dy*5));tx=tx<0?0:tx>WORLD?WORLD:tx;ty=ty<0?0:ty>WORLD?WORLD:ty;
  if(allows(tx,ty,l)){out[0]=tx;out[1]=ty;return 0;}
  if(dx!==0&&allows(tx,y,l)){out[0]=tx;return 1;}
  if(dy!==0&&allows(x,ty,l)){out[1]=ty;return 1;}
  return 2;
}
// P.off maps this page's clock onto server ticks ( tl(now) = the newest tick whose TICK_END could be here by now ),
// P.D is how many ticks after tl a move sent now gets applied , learned from the server's acks
const P={on:false,T:0,x:0,y:0,l:0,dir:[0,0],moves:[],D:2.5,off:0,t0:0};
function tlNow(now){return (now-P.t0)/50+P.off;}
function predReset(T,x,y){Object.assign(P,{on:true,T,x,y,l:0,dir:[0,0],t0:performance.now(),off:T});P.moves.length=0;vis=null;}
function predTick(T,ack,x,y,l,now){
  const s=T-(now-P.t0)/50;
  if(Math.abs(s-P.off)>60)P.off=s;else P.off+=(s-P.off)*(s>P.off?0.25:0.02);   // follow the earliest arrivals
  while(P.moves.length&&P.moves[0].seq<=ack){const m=P.moves.shift();
    if(m.seq===ack){P.dir=m.dir;P.D=clamp(P.D+((T-m.sendTl)-P.D)*0.15,0.3,40);}}
  P.T=T;P.x=x;P.y=y;P.l=l;
  if(DBG){const q=DBG.shown.get(T);if(q){const e=Math.hypot(q[0]-x,q[1]-y);DBG.n++;DBG.sum+=e;if(e>0.01)DBG.bad++;if(e>DBG.max)DBG.max=e;}
    for(const k of DBG.shown.keys())if(k<=T)DBG.shown.delete(k);
    if(T%20===0){const el=$("err");el.style.display="block";el.textContent=`prediction : D ${P.D.toFixed(2)} ticks , ${DBG.bad} of ${DBG.n} ticks off ( mean ${(DBG.sum/Math.max(1,DBG.n)).toFixed(2)} , max ${DBG.max.toFixed(1)} units ) , ${P.moves.length} moves in flight , car ${carV.toFixed(0)} u/s`;}}
}
// ?debug : how often what was shown as now turned out to be where the server put you
const DBG=Q.get("debug")?{shown:new Map(),n:0,bad:0,sum:0,max:0}:null;
function sendMove(d,now){const seq=moveSeq++;send(frame(C_MOVE,[["u32",seq],["f32",d[0]],["f32",d[1]]]));
  if(P.on){P.moves.push({seq,dir:normDir(d[0],d[1]),sendTl:tlNow(now)});if(P.moves.length>400)P.moves.shift();}
  sentDir=d;lastMoveAt=now;}
// where you are now : the confirmed position , run forward to the tick a move sent now would land on
const pa=[0,0],pb=[0,0];let predNext=0,predSlideX=false,predNextTick=0;
function predict(now){
  const target=Math.max(P.T,tlNow(now)+P.D),end=Math.min(Math.floor(target),P.T+80),ms=P.moves;
  let x=P.x,y=P.y,dir=P.dir,i=0,k=P.T;
  const dirAt=kk=>{while(i<ms.length&&ms[i].sendTl+P.D<=kk+0.5){dir=ms[i].dir;i++;}};
  while(k<end){k++;dirAt(k);step1(x,y,dir[0],dir[1],P.l,pa);x=pa[0];y=pa[1];}
  if(DBG&&end>P.T&&!DBG.shown.has(end))DBG.shown.set(end,[x,y]);
  dirAt(k+1);predNext=step1(x,y,dir[0],dir[1],P.l,pb);predSlideX=pb[1]===y;predNextTick=k+1;
  const fr=clamp(target-end,0,1);return [x+(pb[0]-x)*fr,y+(pb[1]-y)*fr];
}

// ---------------------------------------------------------------- weapons
// The server decides every hit ( src/game.c : weapons , health and ammunition ). This sends where you aim , and shows
// what comes back. The table's numbers are the server's ; interval is in ticks , range in units.
const C_SHOOT=0xB7,C_WEAPON=0xB8,C_RELOAD=0xB9,C_ARMS=0xBA,S_ARMS=0xBB,S_HEALTH=0xBC,S_SHOT=0xBD,S_ORDNANCE=0xBE;
const GUNS=[ // name , price , damage , interval , magazine , range , automatic , zoom , what it is
  {n:"Fists",price:0,dmg:8,iv:8,mag:0,range:16,auto:false,zoom:1,note:"no ammunition , very close"},
  {n:"Pistol",price:150,dmg:20,iv:6,mag:8,range:100,auto:false,zoom:1.3,note:"cheap , steady , hit scan"},
  {n:"SMG",price:500,dmg:9,iv:2,mag:24,range:80,auto:true,zoom:1.2,note:"automatic , sprays wide , hit scan"},
  {n:"Shotgun",price:650,dmg:"9×7",iv:16,mag:5,range:60,auto:false,zoom:1.2,note:"brutal up close , slow reload"},
  {n:"Rifle",price:1400,dmg:17,iv:3,mag:20,range:130,auto:true,zoom:2,note:"automatic , accurate zoomed"},
  {n:"Sniper",price:2000,dmg:100,iv:60,mag:4,range:150,auto:false,zoom:3,note:"one shot knockout , very slow"},
  {n:"Launcher",price:3000,dmg:75,iv:30,mag:1,range:150,auto:false,zoom:1.5,note:"a rocket you can dodge , blast"}];
let myWeapon=0,owned=1,reloadUntil=0,reloadLen=1,myHp=100,trigger=false,zoomed=false,nextFireAt=0,aimX=innerWidth/2,aimY=innerHeight/2,hurtAt=-1e9;
const mags=new Array(7).fill(0),spares=new Array(7).fill(0),RELOAD_TICKS=[0,24,40,56,50,120,80];
const hpOf=new Map(),koUntil=new Map(),ordnance=new Map(),tracers=[];
const crateMat=new THREE.MeshLambertMaterial({color:0x4d6b2f,emissive:0x9bd14a,emissiveIntensity:0.45}),rocketMat=new THREE.MeshBasicMaterial({color:0xffb040});
const crateGeo=new THREE.BoxGeometry(7,5,5),rocketGeo=new THREE.SphereGeometry(1.8,8,6);
const cashMat=new THREE.MeshLambertMaterial({color:0xd9b23a,emissive:0xffd54a,emissiveIntensity:0.5}),cashGeo=new THREE.SphereGeometry(3,10,8);
function gunshot(w,x,y){if(!actx||!soundOn)return;const d=Math.hypot(x-me.x,y-me.y),vol=0.5*clamp(1-d/260,0,1);if(vol<=0.01)return;
  const len=w===7?0.6:w===5?0.3:w===3?0.25:0.1,t=actx.currentTime,buf=actx.createBuffer(1,Math.ceil(actx.sampleRate*len),actx.sampleRate),a=buf.getChannelData(0);
  for(let i=0;i<a.length;i++)a[i]=(Math.random()*2-1)*Math.pow(1-i/a.length,3);
  const s=actx.createBufferSource(),lp=actx.createBiquadFilter(),g=actx.createGain();s.buffer=buf;lp.type="lowpass";lp.frequency.value=[600,2600,3200,1400,2200,1800,700,500][w];
  g.gain.value=vol;s.connect(lp);lp.connect(g);g.connect(master);s.start(t);}
function tracer(x0,y0,x1,y1,w){const m=new THREE.Line(new THREE.BufferGeometry().setFromPoints([new THREE.Vector3(x0,groundY(x0,y0)+7,y0),new THREE.Vector3(x1,groundY(x1,y1)+7,y1)]),
    new THREE.LineBasicMaterial({color:w===5?0xbfe8ff:0xffe28a,transparent:true,fog:false}));scene.add(m);tracers.push({m,life:w===5?0.35:0.1,max:w===5?0.35:0.1});}
// the way you're aiming : from you to where the pointer's ray crosses chest height
const ray=new THREE.Raycaster(),ndc=new THREE.Vector2();
function aimAngle(){ndc.set(aimX/innerWidth*2-1,-(aimY/innerHeight)*2+1);ray.setFromCamera(ndc,camera);
  const o=ray.ray.origin,d=ray.ray.direction,h=(me.gy||0)+7,t=(h-o.y)/d.y;
  if(t>0&&isFinite(t)){const x=o.x+d.x*t-me.x,y=o.z+d.z*t-me.y;if(Math.hypot(x,y)>2)return Math.atan2(y,x);}
  return Math.atan2(d.z,d.x);}
function nearestAngle(){let best=null,bd=GUNS[myWeapon].range;for(const o of others.values()){const d=Math.hypot(o.x-me.x,o.y-me.y);if(d<bd){bd=d;best=o;}}
  if(van&&van.st===VAN_OUT&&vanEnt&&Math.hypot(vanEnt.x-me.x,vanEnt.y-me.y)<bd)best=vanEnt;
  return best?Math.atan2(best.y-me.y,best.x-me.x):me.ang;}
function fire(angle){const now=performance.now(),g=GUNS[myWeapon];
  if(layer!==0||now<nextFireAt||now<reloadUntil)return;
  if(myWeapon&&!mags[myWeapon]){if(spares[myWeapon])send(frame(C_RELOAD,[]));else say("Empty. Find an ammo crate, or knock somebody out.",1800);nextFireAt=now+600;return;}
  nextFireAt=now+g.iv*50;const a=angle??aimAngle();me.ang=a;
  send(frame(C_SHOOT,[["u8",zoomed?1:0],["f32",a],["u32",Math.max(0,tick-2)]]));}
function selectGun(w){if(!(owned&(1<<w))){say("You haven't got the "+GUNS[w].n.toLowerCase()+". Press C for the gun counter.",1800);return;}send(frame(C_WEAPON,[["u8",w]]));}
function reload(){if(myWeapon&&mags[myWeapon]<GUNS[myWeapon].mag&&!spares[myWeapon])say("No spare rounds.",1200);else send(frame(C_RELOAD,[]));}
function buyGun(w){if(w>=1&&w<GUNS.length&&!(owned&(1<<w)))send(frame(C_ARMS,[["u8",w]]));}
function renderGuns(){let h="";for(let i=1;i<GUNS.length;i++){const g=GUNS[i],has=!!(owned&(1<<i));
  h+=`<button data-gun="${i}" class="${has?"own":""}" ${has||cash+stash<g.price?"disabled":""}><span>${i}. <b>${g.n}</b>${has?" (yours)":""}<small>${g.note}<br>damage ${g.dmg} · ${(20/g.iv).toFixed(1)}/s · mag ${g.mag} · reload ${(RELOAD_TICKS[i]/20).toFixed(1)} s · range ${g.range} · zoom ${g.zoom}×</small></span><span>$${g.price.toLocaleString()}</span></button>`;}
  $("gunlist").innerHTML=h;}
function toggleGuns(on){const el=$("guns");const show=on??el.style.display!=="block";el.style.display=show?"block":"none";if(show){toggleLot(false);renderGuns();play("ui",0.4);}}
function onArms(dv,p){const was=spares.reduce((a,b)=>a+b,0),before=myWeapon;
  myWeapon=dv.getUint8(p);owned=dv.getUint8(p+1);const left=dv.getUint8(p+2),why=dv.getUint8(p+3);
  for(let i=0;i<7;i++){mags[i]=dv.getUint8(p+4+i*2);spares[i]=dv.getUint8(p+5+i*2);}
  if(why===3||why===4||why===1){reloadUntil=performance.now()+left*50;reloadLen=Math.max(1,left*50);if(left)play("ui",0.3,0.7);}
  const got=spares.reduce((a,b)=>a+b,0)-was;
  if(why===1){big(GUNS[myWeapon].n.toUpperCase(),"one magazine in it · ammunition isn't sold","#ffcf6b",2600);play("cash",0.6,0.8);}
  if(why===5){say("Ammo crate: +"+got+" rounds.",1800);play("pickup",0.7);}
  if(why===6&&got>0){say("You took "+got+" rounds off them.",2000);}
  if(myWeapon!==before){trigger=false;zoomed=false;}
  cv.style.cursor=myWeapon?"crosshair":"";renderGuns();}
function onHealth(dv,p){const id=dv.getUint32(p,true),hp=dv.getUint8(p+4),what=dv.getUint8(p+5),by=dv.getUint32(p+6,true),o=id===myId?me:others.get(id),now=performance.now();
  if(id===myId){myHp=hp;if(what===1){hurtAt=now;shake=Math.max(shake,0.45);play("punch",0.6,1.1);}
    if(what===2){big("KNOCKED OUT",(by?(names.get(by)||"somebody")+" got you":"your own rocket")+" · you wake up at the hospital","#ff4d4d",3600);play("punch",0.9,0.7);thud(0.8);trigger=false;zoomed=false;}}
  else{hpOf.set(id,hp);if(what===2){koUntil.set(id,now+2500);if(by===myId)big("KNOCKOUT",(names.get(id)||"somebody")+" is off to hospital","#7dde6a",2400);}}
  if(o&&what)burst(o.x,o.y,"#d8352a",what===2?30:6);}
function onShot(dv,p){const id=dv.getUint32(p,true),w=dv.getUint8(p+4),x=dv.getFloat32(p+5,true),y=dv.getFloat32(p+9,true),ex=dv.getFloat32(p+13,true),ey=dv.getFloat32(p+17,true);
  if(w===7){burst(ex,ey,"#ff9c3a",70);burst(ex,ey,"#ffe28a",30);gunshot(7,ex,ey);shake=Math.max(shake,clamp(1.2-Math.hypot(ex-me.x,ey-me.y)/150,0,1));return;}
  const o=id===myId?me:others.get(id);if(o&&id!==myId)o.ang=Math.atan2(ey-y,ex-x);
  gunshot(w,x,y);if(w===0){if(o)burst(ex,ey,"#cccccc",3);return;}
  if(w!==6)tracer(o?o.x:x,o?o.y:y,ex,ey,w);burst(ex,ey,"#ffd27a",3);}
function onOrdnance(dv,p){const n=dv.getUint8(p),now=performance.now();
  for(let i=0,q=p+1;i<n;i++,q+=11){const kind=dv.getUint8(q),id=dv.getUint16(q+1,true),x=dv.getFloat32(q+3,true),y=dv.getFloat32(q+7,true),key=kind*65536+id;
    let o=ordnance.get(key);if(!o){o={kind,m:new THREE.Mesh(kind===1?crateGeo:kind===2?rocketGeo:kind===4?hotCashGeo:cashGeo,kind===1?crateMat:kind===2?rocketMat:kind===4?hotCashMat:cashMat)};scene.add(o.m);ordnance.set(key,o);}
    o.x=x;o.y=y;o.until=now+(kind===2?150:700);if(kind===4)o.m.rotation.y=id*1.7;o.m.position.set(x,groundY(x,y)+(kind===2?7:2.5),y);
    if(kind===2)burst(x,y,"#999999",2);}}
function updateArms(now,dt){
  for(const [k,o] of ordnance){if(now>o.until){scene.remove(o.m);ordnance.delete(k);}else if(o.kind===1)o.m.rotation.y=now/900;}
  hotCashMat.emissiveIntensity=0.15+0.35*(0.5+0.5*Math.sin(now/160));
  for(let i=tracers.length-1;i>=0;i--){const t=tracers[i];t.life-=dt;t.m.material.opacity=clamp(t.life/t.max,0,1);
    if(t.life<=0){scene.remove(t.m);t.m.geometry.dispose();t.m.material.dispose();tracers.splice(i,1);}}
  if(joined&&trigger&&GUNS[myWeapon].auto)fire();
  $("hurt").style.opacity=clamp(1-(now-hurtAt)/500,0,1)*0.8;
  const el=$("arms");el.style.display=myId&&layer===0?"block":"none";
  const g=GUNS[myWeapon],reloading=now<reloadUntil,t=myWeapon+":"+mags[myWeapon]+":"+spares[myWeapon]+":"+myHp+":"+owned+":"+reloading;
  if(el.dataset.t!==t){el.dataset.t=t;
    $("hpfill").style.width=myHp+"%";$("hpfill").style.background=hpColor(myHp);$("hpnum").textContent=myHp;
    $("gunname").textContent=g.n;$("ammo").innerHTML=myWeapon?`<b class="${mags[myWeapon]?"":"dry"}">${mags[myWeapon]}</b> / ${spares[myWeapon]}${reloading?" · reloading":""}`:"";
    let h="";for(let i=0;i<7;i++)if(owned&(1<<i))h+=`<span class="${i===myWeapon?"on":""}">${i+1} ${GUNS[i].n}</span>`;$("slots").innerHTML=h;}
  $("reloadbar").style.width=reloading?(100-100*(reloadUntil-now)/reloadLen)+"%":"0";
}
function hpColor(h){return h>60?"#5fd04a":h>30?"#ffb020":"#ff4034";}

// ---------------------------------------------------------------- driving
// Every player moves at exactly 100 units/s or not at all ( the core rule ), so the car keeps a speed of its own
// here and gets it across as a throttle : forward on some ticks , stopped on the others. Half speed is every other
// tick. That gives it what a car has : it pulls away , coasts , brakes , reverses slowly , turns tighter when slow ,
// and hits things. All of it is ordinary MOVEs , so the server's movement , and the bots' checks , stay exact.
let carV=0,carSteer=0,carYawRate=0,carAccel=0,drift=0,owed=0,schedK=-1,lastJudged=0,shake=0,skid=0,braking=false,throttle=0,vis=null;
function drive(now,dt){
  const k=c=>keys.has(c);
  let thr=(k("w")||k("arrowup"))?1:0,brk=(k("s")||k("arrowdown"))?1:0,st=((k("d")||k("arrowright"))?1:0)-((k("a")||k("arrowleft"))?1:0);
  const hb=k(" ")||k("shift");
  if(stickDir){const f=-stickDir[1];thr=Math.max(0,f);brk=Math.max(0,-f);st=stickDir[0];}
  const v0=carV,here=vis||[me.x,me.y],off=terr&&terr[cellOf(here[1])*GRID+cellOf(here[0])]===1,top=off?112*OFFROAD[myCar||1]:112;
  carSteer+=clamp(st-carSteer,-dt*(st?3.4:5.5),dt*(st?3.4:5.5));
  if(thr&&carV>=-1)carV+=68*(1-carV/top)*dt;            // 0 to 60 in about a second , flat out in three
  else if(thr)carV+=180*dt;                              // out of reverse
  else if(brk&&carV>2)carV-=190*dt;                      // the brakes
  else if(brk)carV=Math.max(-38,carV-45*dt);             // reverse , slowly
  if(!thr&&!brk){const d=(hb?130:24)*dt;carV=Math.abs(carV)<=d?0:carV-Math.sign(carV)*d;}  // coasting
  else if(hb){const d=90*dt;carV=Math.abs(carV)<=d?0:carV-Math.sign(carV)*d;}
  if(off&&carV>top*0.9){carV-=Math.min(carV-top*0.9,70*dt);}                  // grass and sand drag it back
  carV=clamp(carV,-38,100);
  const av=Math.abs(carV),grip=clamp(av/20,0,1)*(1-0.45*clamp(av/100,0,1));
  carYawRate=carSteer*2.4*grip*(carV<0?-1:1)*(hb?1.75:1);carHeading+=carYawRate*dt;
  drift+=((hb&&av>30?carSteer*0.55:0)-drift)*(1-Math.exp(-dt*(hb?4:2.5)));   // the back steps out on the handbrake
  carAccel+=((dt>0?(carV-v0)/dt:0)-carAccel)*(1-Math.exp(-dt*8));
  braking=(brk&&carV>2)||(thr&&carV<-1)||(hb&&av>1);throttle=thr;
  const lat=Math.abs(carYawRate)*av;
  skid=clamp(Math.max(hb&&av>25?0.6+av/250:0,brk&&carV>55?(carV-40)/60:0,(lat-85)/60),0,1);
  if(!P.on)return;
  // the throttle , one decision a tick , for the tick a move sent now will land on
  const K=Math.floor(tlNow(now)+P.D+0.5);
  if(K!==schedK){const n=schedK<0?1:clamp(K-schedK,1,4);schedK=K;
    owed=av<0.5?0:clamp(owed+av/20*n,-5,10);let on=owed>=2.5;if(on)owed-=5*n;
    const sg=carV<0?-1:1;
    if(on&&van){const c=Math.cos(carHeading)*sg,s_=Math.sin(carHeading)*sg,[L,W]=[CARS[myCar||1][2],CARS[myCar||1][3]],r=W/2,f=L/2-r;
      if(vanBlocks(here[0]+c*f,here[1]+s_*f,c,s_,r)||vanBlocks(here[0],here[1],c,s_,r)){on=false;owed=0;
        if(av>12){const k=clamp(av/100,0,1);carV=-carV*0.18;shake=Math.max(shake,0.35+k*0.9);thud(k);play("punch",0.25+0.6*k,0.4+0.2*k);burst(here[0]+c*L/2,here[1]+s_*L/2,"#ffd27a",Math.round(8+k*30));}
        else carV=0;}}
    const d=on?[Math.cos(carHeading)*sg,Math.sin(carHeading)*sg]:[0,0],cur=sentDir[0]!==0||sentDir[1]!==0;
    if(on!==cur||(on&&Math.abs(angDiff(Math.atan2(d[1],d[0]),Math.atan2(sentDir[1],sentDir[0])))>0.02))sendMove(d,now);}
}
// what the coming tick does to the car : a wall square on stops it dead , a glancing one scrapes it along
function judge(now){
  if(predNextTick===lastJudged)return;lastJudged=predNextTick;
  const av=Math.abs(carV);
  if(predNext===2&&av>12){const f=clamp(av/100,0,1),sg=Math.sign(carV);
    carV=-carV*0.18;owed=0;shake=Math.max(shake,0.35+f*0.9);thud(f);play("punch",0.25+0.6*f,0.5+0.2*f);
    const u=me.obj&&me.obj.userData,L=u&&u.L?u.L:22;burst(me.x+Math.cos(carHeading)*L/2*sg,me.y+Math.sin(carHeading)*L/2*sg,"#ffd27a",Math.round(8+f*30));}
  else if(predNext===1&&av>25){const ax=predSlideX?(Math.cos(carHeading)>=0?0:Math.PI):(Math.sin(carHeading)>=0?Math.PI/2:-Math.PI/2);
    carHeading=lerpAng(carHeading,carV<0?ax+Math.PI:ax,0.25);carV*=0.93;shake=Math.max(shake,0.15);if(Math.random()<0.4)scrape();}
}
function advanceMe(now,dt){
  if(!P.on||!terr){advance(me,now,dt);return;}
  const q=predict(now),driving=layer===1;
  if(driving)judge(now);
  if(!vis||Math.hypot(q[0]-vis[0],q[1]-vis[1])>60)vis=[q[0],q[1]];
  else if(driving){vis[0]+=Math.cos(carHeading)*carV*dt;vis[1]+=Math.sin(carHeading)*carV*dt;
    const f=1-Math.exp(-dt*5);vis[0]+=(q[0]-vis[0])*f;vis[1]+=(q[1]-vis[1])*f;}
  else{const f=1-Math.exp(-dt*30);vis[0]+=(q[0]-vis[0])*f;vis[1]+=(q[1]-vis[1])*f;}
  const dx=vis[0]-me.x,dy=vis[1]-me.y,d=Math.hypot(dx,dy);
  me.speed=me.speed*0.8+(dt>0?d/dt:0)*0.2;
  if(d>0.02&&!driving){me.ang=lerpAng(me.ang,Math.atan2(dy,dx),1-Math.exp(-dt*14));me.step+=d*0.32;}
  me.x=vis[0];me.y=vis[1];
}

async function connect(name){
  const url=await wsURL();
  ws=new WebSocket(url);ws.binaryType="arraybuffer";
  let pending=new Uint8Array(0);
  ws.onopen=()=>{ws.send(frame(C_HELLO,[["str",name]]));};
  ws.onclose=()=>{say("Lost the connection. Reload to walk back in.",60000);};
  ws.onmessage=ev=>{
    const tm=PERF?performance.now():0;
    const chunk=new Uint8Array(ev.data);
    const all=new Uint8Array(pending.length+chunk.length);all.set(pending);all.set(chunk,pending.length);
    const dv=new DataView(all.buffer);let p=0;
    while(p+2<=all.length){const len=dv.getUint16(p,true);if(p+2+len>all.length)break;onFrame(all[p+2],dv,p+3,len-1);p+=2+len;}
    pending=all.slice(p);
    if(PERF){PERF.bytes+=chunk.length;PERF.msgs++;PERF.decode+=performance.now()-tm;}
  };
}
function rstr(dv,p){const n=dv.getUint8(p);return [td.decode(new Uint8Array(dv.buffer,p+1,n)),p+1+n];}
function onFrame(op,dv,p,n){
  const now=performance.now();
  switch(op){
    case S_WELCOME:{myId=dv.getUint32(p,true);const x=dv.getFloat32(p+8,true),y=dv.getFloat32(p+12,true);me.x=me.px=me.tx=x;me.y=me.py=me.ty=y;
      predReset(dv.getUint32(p+4,true),x,y);
      const [nm]=rstr(dv,p+16);names.set(myId,nm);big("DAY THREE","you're out. stay out.","#ffcf6b",2600);break;}
    case S_ARMS:onArms(dv,p);break;
    case S_HEALTH:onHealth(dv,p);break;
    case S_SHOT:onShot(dv,p);break;
    case S_ORDNANCE:onOrdnance(dv,p);break;
    case S_VAN:onVan(dv,p);break;
    case S_VANPOS:onVanPos(dv,p);break;
    case S_JACK:onJack(dv.getUint8(p),dv.getUint32(p+1,true),dv.getUint8(p+5),dv.getUint8(p+6));break;
    case S_STASH:onStash(dv,p);break;
    case S_LOCKUPS:{const n=dv.getUint8(p),list=[];for(let i=0,q=p+1;i<n;i++,q+=8)list.push([dv.getFloat32(q,true),dv.getFloat32(q+4,true)]);buildLockups(list);break;}
    case S_INFO:{const id=dv.getUint32(p,true);const [nm]=rstr(dv,p+4);names.set(id,nm);break;}
    case S_STATE:{const cnt=dv.getUint16(p+4,true);let q=p+6;if(PERF)PERF.recs+=cnt;
      for(let i=0;i<cnt;i++,q+=13){const id=dv.getUint32(q,true),x=dv.getFloat32(q+4,true),y=dv.getFloat32(q+8,true),f=dv.getUint8(q+12);
        if(id===myId)continue;let o=others.get(id);if(!o){o=ent(x,y,f);o.ang=hash(id,1)*6.28;others.set(id,o);}
        else{const dt=(now-o.seen)/1000;if(dt>0.01&&dt<1){const v=Math.hypot(x-o.tx,y-o.ty)/dt;o.spd=o.spd===undefined?v:o.spd*0.5+v*0.5;}setTarget(o,x,y,now);}
        o.flags=f;o.seen=now;}
      break;}
    case S_LEAVE:{const cnt=dv.getUint16(p+4,true);for(let i=0;i<cnt;i++)drop(dv.getUint32(p+6+i*4,true));break;}
    case S_RESULT:{const out=dv.getUint16(p+4,true);balance=dv.getBigUint64(p+6,true);showFind(out);break;}
    case S_HOTSPOT:{hot={x:dv.getFloat32(p+4,true),y:dv.getFloat32(p+8,true),r:dv.getFloat32(p+12,true)};jobKind=districtAt(hot.x,hot.y);break;}
    case S_TICK_END:{tick=dv.getUint32(p,true);const l=dv.getUint8(p+17);
      if(P.on)predTick(tick,dv.getUint32(p+4,true),dv.getFloat32(p+8,true),dv.getFloat32(p+12,true),l,now);
      else setTarget(me,dv.getFloat32(p+8,true),dv.getFloat32(p+12,true),now);
      me.flags=dv.getUint8(p+16);
      if(l!==layer){layer=l;play("door",0.5);carV=0;drift=0;owed=0;if(layer===1)carHeading=jackHeading!==null?jackHeading:me.ang;else me.ang=carHeading;jackHeading=null;updateHud();}else updateStars();break;}
    case S_REJECT:{const o=dv.getUint8(p),r=dv.getUint8(p+1);
      if(o===C_LAYER&&r===16)say(layer?"You can only get out where you can stand.":"Not here: you can only drive where you could walk.");
      else if(o===C_LAYER&&r===17)say("You need wheels first. Press B for Dale's lot.");
      else if(o===C_BUY&&r===2)say("Dale doesn't do credit. Not enough cash, even with your lockup.");
      else if(o===C_TIP)say(r===3?"Give it a rest. One tip every 20 seconds.":r===2?"They're clean. Nothing to tell the police.":"They're not near enough to point out.");
      else if(o===C_RACE)say(r===1?"No race is taking entries right now.":r===3?"The entry's $"+(race?race.fee:50)+". You haven't got it.":r===4?"The race is full.":"Pull up at the start line, in your car, to enter.");
      else if(o===C_ARMS)say(r===2?"Not enough cash for that, even with your lockup.":"You've got one of those already.",1800);
      else if(o===C_JACK)say(r===3?"They're moving too fast to get the door open.":r===4?"Step out onto the road beside it.":r===5?"Not now. They've only just got in, or you've only just jacked one.":r===1?"Get out of the car first.":"Nobody in a car within reach.",1800);
      else if(o===C_STASH)say(r===2?"Not with stars on you. You'd lead them straight to it. Lose the heat first.":r===3?"Nothing to move.":"Find a lockup first: the green doors on the map.",2600);
      else if(o===C_SHOOT){trigger=false;say(r===1?"Not from the car.":r===2?"Get your breath back first.":"Empty. Find an ammo crate, or knock somebody out.",1500);}
      else if(o===C_RUN)say(layer===1?"Nowhere to send you from here. Try out on the streets.":"Dale's runs are by car. Get in first (F).");break;}
    case S_RUN:{const st=dv.getUint8(p),x=dv.getFloat32(p+1,true),y=dv.getFloat32(p+5,true),due=dv.getUint32(p+9,true),pay=dv.getUint32(p+13,true);
      if(st===RUN_ON){const fresh=!run;run={x,y,due,pay,kind:districtAt(x,y)};
        if(fresh){big("DALE'S RUN","a package for "+(run.kind?KIND_NAME[run.kind]:"across town")+" · $"+pay+" , more if you're quick","#5dff8a",2800);play("ui",0.7);}}
      else if(st===RUN_DONE){big("DELIVERED","+$"+pay.toLocaleString()+" · Dale's pleased","#7dde6a",2800);play("cash",0.9);play("pickup",0.6);burst(me.x,me.y,"#5dff8a",40);run=null;}
      else if(st===RUN_LATE){big("TOO LATE","Dale's going to hear about this","#ff9c4d",2600);play("punch",0.4,0.7);run=null;}
      else{if(run)say("You called the run off.");run=null;}
      updateRun(now);break;}
    case S_COPS:{const cnt=dv.getUint8(p);
      for(let i=0,q=p+1;i<cnt;i++,q+=12){const id=dv.getUint16(q,true),x=dv.getFloat32(q+2,true),y=dv.getFloat32(q+6,true),h=dv.getUint8(q+10)/256*Math.PI*2,st=dv.getUint8(q+11);
        let o=cops.get(id);if(!o){o=ent(x,y,0x80);o.cop=true;o.ang=h;cops.set(id,o);}else setTarget(o,x,y,now);
        o.flags=0x80;o.heading=h;o.copState=st;o.seen=now;}
      break;}
    case S_CHASE:{const what=dv.getUint8(p),n=dv.getUint8(p+1),seen=dv.getUint8(p+2),left=dv.getUint8(p+3);
      if(what===CHASE_ON){if(!chase){big("THE POLICE","three stars , and they've come for you. Lose them.","#6f97ff",2600);play("ui",0.6,0.7);}
        chase={cops:n,seen,left,at:now};}
      else if(what===CHASE_LOST){chase=null;big("LOST THEM","the heat's off , for now","#7dde6a",2600);play("ui",0.7,1.2);}
      else chase=null;
      break;}
    case S_SHOPS:{const n=dv.getUint8(p),list=[];for(let i=0,q=p+1;i<n;i++,q+=17)list.push([dv.getFloat32(q,true),dv.getFloat32(q+4,true),dv.getFloat32(q+8,true),dv.getFloat32(q+12,true),dv.getUint8(q+16)]);
      buildShops(list);break;}
    case S_SHOP:{const r=dv.getUint8(p),cost=dv.getUint32(p+1,true);
      if(r===SHOP_DONE){big("CLEAN SLATE","a respray for $"+cost+" · nobody's looking for you now","#ff7ad9",2800);noiseHit(1,7000,1.1,0.22);play("cash",0.6,0.8);
        burst(me.x,me.y,"#ff7ad9",40);burst(me.x,me.y,"#8fd8ff",30);chase=null;}
      else if(r===SHOP_BROKE)say("A respray's $"+cost+". You haven't got it.");
      else if(r===SHOP_WATCHED)say("Not with the police watching. Lose them first, then come back.",3200);
      else say("Clean Slate: nothing to spray off you today.",1600);
      break;}
    case S_TIP:{const what=dv.getUint8(p),id=dv.getUint32(p+1,true),amt=dv.getUint32(p+5,true),nm=names.get(id)||"somebody";
      if(what===TIP_TAKEN){lastTip=now;say("You called it in on "+nm+". If the police pick them up in the next minute , half of it's yours.",4200);play("ui",0.5);}
      else if(what===TIP_SNITCHED){big("SNITCHED ON",nm+" called the police on you","#ff9c4d",2800);play("punch",0.4,1.3);}
      else if(what===TIP_BOUNTY){big("BOUNTY","+$"+amt.toLocaleString()+" · the police picked "+nm+" up","#7dde6a",3000);play("cash",0.9);play("pickup",0.5);}
      break;}
    case S_RACE:{const st=dv.getUint8(p),no=dv.getUint32(p+1,true),start=dv.getUint32(p+5,true),end=dv.getUint32(p+9,true),fee=dv.getUint16(p+13,true),
        purse=dv.getUint16(p+15,true),entrants=dv.getUint8(p+17),np=dv.getUint8(p+18);let q=p+19;const pts=[];
      for(let i=0;i<np;i++,q+=8)pts.push([dv.getFloat32(q,true),dv.getFloat32(q+4,true)]);
      const nr=dv.getUint8(q++),res=[];for(let i=0;i<nr;i++){const id=dv.getUint32(q,true),t=dv.getUint32(q+4,true),prize=dv.getUint32(q+8,true);const [nm,q2]=rstr(dv,q+12);q=q2;res.push({id,t,prize,nm:nm||names.get(id)||"somebody"});}
      const fresh=!race||race.no!==no;race={st,no,start,end,fee,purse,entrants,pts,res,kind:districtAt(pts[0][0],pts[0][1])};
      if(fresh&&st===RACE_OPEN){racer=null;feed("🏁 Street race in "+(race.kind?KIND_NAME[race.kind]:"the city")+" in "+Math.round((start-tick)/20)+" s · $"+fee+" to enter · bring a car");
        if(myCar)say("A street race is starting in "+(race.kind?KIND_NAME[race.kind]:"the city")+". Pull up at the chequered beam and press G to enter.",4200);}
      if(st===RACE_ON&&!(racer&&racer.on))say("The street race is on: "+entrants+(entrants===1?" racer":" racers")+" out on the streets.",2600);
      if(st===RACE_OVER){
        if(res.length)feed("🏁 "+res[0].nm+" won the street race in "+(res[0].t/20).toFixed(1)+" s"+(res[0].prize?" · $"+res[0].prize.toLocaleString():""));
        else feed(entrants?"🏁 Nobody finished the street race. The house keeps the pot.":"🏁 Nobody turned up for the street race.");
        race=null;}
      break;}
    case S_RACER:{const what=dv.getUint8(p),next=dv.getUint8(p+1),place=dv.getUint8(p+2),t=dv.getUint32(p+3,true),amt=dv.getUint32(p+7,true);
      if(!racer)racer={};racer.next=next;
      if(what===RACER_ENTERED){if(!racer.in){racer.in=true;big("YOU'RE IN","$"+amt+" entry paid · stay on the line till it goes","#ffffff",2400);play("cash",0.5,0.8);}}
      else if(what===RACER_WITHDRAWN){racer=null;say("You pulled out. Your $"+amt+" is back.");}
      else if(what===RACER_SCRATCHED){racer=null;big("SCRATCHED","you weren't on the line in your car when it went · $"+amt+" back","#ff9c4d",2800);}
      else if(what===RACER_GO){racer.on=true;racer.goAt=performance.now();big("GO!","checkpoint 1 of "+(race?race.pts.length-2:4)+" , then the finish","#7dde6a",1400);beep(1046,0.5,0.16);}
      else if(what===RACER_CHECKPOINT){const k=next-1,n=race?race.pts.length-2:4;big("CHECKPOINT "+k+"/"+n,(t/20).toFixed(1)+" s","#ffd84a",1100);beep(784,0.18);beep(1175,0.25,0.08);
        if(race)burst(race.pts[k][0],race.pts[k][1],"#ffd84a",30);}
      else if(what===RACER_FINISHED){racer.on=false;racer.done=true;racer.place=place;
        big(["","1ST!","2ND","3RD"][place]||place+"TH",(t/20).toFixed(1)+" s · "+(place<=3?"you're in the money":"no prize this time"),place===1?"#ffd84a":"#ffffff",3200);
        beep(1046,0.2);setTimeout(()=>beep(1318,0.2),150);setTimeout(()=>beep(1568,0.45),300);burst(me.x,me.y,"#ffffff",50);burst(me.x,me.y,"#ffd84a",40);}
      else if(what===RACER_DNF){racer=null;big("OUT OF THE RACE",layer===1?"the clock ran out":"you got out of the car","#ff9c4d",2600);play("punch",0.4,0.8);}
      else if(what===RACER_PRIZE){big("PRIZE MONEY","+$"+amt.toLocaleString()+" from the pot","#7dde6a",3000);play("cash",0.9);play("pickup",0.6);racer=null;}
      break;}
    case S_HORN:{const id=dv.getUint32(p,true),o=id===myId?me:others.get(id);if(o){horn(o.x,o.y,id===myId);o.hornUntil=now+450;}break;}
    case S_CHAT:{const id=dv.getUint32(p,true);const [t]=rstr(dv,p+4);
      const o=id===myId?me:others.get(id);if(o){o.bubble=t;o.bubbleUntil=now+6000;}break;}
    case S_FEED:{const type=dv.getUint8(p);const [nm,q]=rstr(dv,p+5);const extra=dv.getUint16(q,true);
      if(type===5)feed("👊 "+nm+" was knocked out and lost $"+extra.toLocaleString());
      else if(type===1)feed("💰 "+nm+" just walked off with a BAG OF CASH");
      else if(type===2&&CARS[extra])feed("🚗 "+nm+" drove a "+CARS[extra][0]+" off Dale's lot");
      else if(type===4)feed("🚨 "+nm+" got picked up by the police with $"+extra.toLocaleString()+" on them");
      else if(type===6)feed("💥 "+nm+" cracked the armoured van · $"+(extra*10).toLocaleString()+" on the street");
      else if(type===8&&CARS[extra])feed("🔑 "+nm+" pulled somebody out of a "+CARS[extra][0]+" and drove off in it");
      else if(type===7)feed("🚚 The armoured van got through. Nobody laid a finger on it.");
      else if(type===3)feed("📞 Word is there's a job going down in "+(jobKind?KIND_NAME[jobKind]:"the city")+".");break;}
    case S_BOARD:{const cnt=dv.getUint8(p);let q=p+1,html="";
      for(let i=0;i<cnt;i++){const id=dv.getUint32(q,true),b=dv.getBigUint64(q+4,true);const [nm,q2]=rstr(dv,q+12);q=q2;
        html+=`<div><span>${i+1}. ${esc(nm)}${id===myId?" ★":""}</span><span>${b.toLocaleString()}</span></div>`;}
      $("rows").innerHTML=html||'<div style="color:#8a8577">nobody has scored yet</div>';break;}
    case S_WALLET:{const c=dv.getUint32(p,true),h=dv.getUint16(p+4,true),car=dv.getUint8(p+6),why=dv.getUint8(p+7);
      const lost=cash-c,heat0=heat;cash=c;heat=h;
      if(why===3){big("BUSTED","they took $"+lost.toLocaleString()+" off you","#ff4d4d",3200);play("punch",0.8);}
      if(why===5){big("PICKED UP","the police took $"+lost.toLocaleString()+" off you","#ff4d4d",3200);play("punch",0.9,0.8);thud(0.6);shake=Math.max(shake,0.8);}
      if(why===2){play("ui",0.7);if(car!==myCar)big("NEW WHEELS","a "+CARS[car][0]+", waiting at the kerb. F to get in.","#7dde6a",2600);}
      if(why===11){play("ui",0.7);}
      if(why===12&&lost>0)say("You dropped $"+lost.toLocaleString()+".",2600);
      if(why===13){if(h>heat0+40){big("+$"+(-lost).toLocaleString(),"a dye pack went off · everybody knows you've got it","#ff5a3a",2400);noiseHit(0.8,2500,0.3,0.3);}
        else say("+$"+(-lost).toLocaleString()+" picked up.",2600);play("cash",0.8);}
      myCar=car;updateHud();renderLot();renderGuns();break;}
  }
}
function drop(id){hpOf.delete(id);koUntil.delete(id);const o=others.get(id);if(!o)return;if(o.obj)scene.remove(o.obj);if(o.el)o.el.remove();others.delete(id);}

// ---------------------------------------------------------------- HUD
function esc(s){return s.replace(/[&<>"]/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;"}[c]));}
function feed(t){const d=document.createElement("div");d.textContent=t;const f=$("feed");f.appendChild(d);
  while(f.children.length>5)f.removeChild(f.firstChild);setTimeout(()=>d.remove(),10000);}
let bigTimer=0,msgTimer=0;
function big(t,sub,color,ms){const el=$("big");el.innerHTML=esc(t)+(sub?"<small>"+esc(sub)+"</small>":"");el.style.color=color;el.style.opacity=1;
  clearTimeout(bigTimer);bigTimer=setTimeout(()=>el.style.opacity=0,ms);}
function say(t,ms=2600){const el=$("msg");el.textContent=t;el.style.opacity=1;clearTimeout(msgTimer);msgTimer=setTimeout(()=>el.style.opacity=0,ms);}
function showFind(o){big("+ "+FINDS[o][0],null,FINDS[o][1],o>=4?3200:1100);play(o>=4?"pickup":"cash",o>=4?0.9:0.45,o>=4?1:0.9+o*0.06);
  burst(me.x,me.y,FINDS[o][1],o>=4?60:6+o*4);updateHud();}
function stars(f){const m=(f>>4)&7;return m<=5?m:0;}
function updateStars(){const n=stars(me.flags);let s="";for(let i=0;i<5;i++)s+=i<n?"<b>★</b>":"★";if($("stars").innerHTML!==s)$("stars").innerHTML=s;}
function updateHud(){$("cash").textContent="$"+cash.toLocaleString();$("take").textContent="take "+balance.toLocaleString();
  $("stash").textContent=stash>0?"lockup $"+stash.toLocaleString():"";
  $("car").textContent=layer===1&&myCar?"driving the "+CARS[myCar][0]+" · heat cools fast":myCar?"your "+CARS[myCar][0]+" is a phone call away · F to get in":"on foot";updateStars();}
function renderLot(){let h="";for(let i=1;i<CARS.length;i++){const c=CARS[i];
  h+=`<button data-car="${i}" class="${myCar===i?"own":""}" ${cash+stash<c[1]&&myCar!==i?"disabled":""}><span>${i}. ${c[0]}${myCar===i?" (yours)":""}</span><span>$${c[1].toLocaleString()}</span></button>`;}
  $("cars").innerHTML=h;}
$("cars").addEventListener("click",e=>{const b=e.target.closest("button");if(b&&!b.disabled)buy(+b.dataset.car);});
function buy(i){if(i>=1&&i<CARS.length&&i!==myCar)send(frame(C_BUY,[["u8",i]]));}
function toggleLot(on){const el=$("lot");const show=on??el.style.display!=="block";el.style.display=show?"block":"none";if(show){renderLot();play("ui",0.4);}}
function compass(dx,dy){const a=(Math.atan2(dy,dx)*180/Math.PI+360+22.5)%360;return["E","SE","S","SW","W","NW","N","NE"][Math.floor(a/45)];}

// sparks when you find something
const sparks=[];
const sparkGeo=new THREE.BufferGeometry();sparkGeo.setAttribute("position",new THREE.Float32BufferAttribute(new Float32Array(600),3));
sparkGeo.setAttribute("color",new THREE.Float32BufferAttribute(new Float32Array(600),3));
const sparkPts=new THREE.Points(sparkGeo,new THREE.PointsMaterial({size:1.8,vertexColors:true,transparent:true,depthWrite:false}));sparkPts.frustumCulled=false;scene.add(sparkPts);
function burst(x,y,c,n){const cc=col(c);for(let i=0;i<n&&sparks.length<200;i++)sparks.push({x,y:groundY(x,y)+8,z:y,vx:(Math.random()-.5)*40,vy:20+Math.random()*40,vz:(Math.random()-.5)*40,life:1,c:cc});}
function stepSparks(dt){const pos=sparkGeo.attributes.position.array,cl=sparkGeo.attributes.color.array;
  for(let i=sparks.length-1;i>=0;i--){const s=sparks[i];s.x+=s.vx*dt;s.y+=s.vy*dt;s.z+=s.vz*dt;s.vy-=60*dt;s.life-=dt*0.9;if(s.life<=0)sparks.splice(i,1);}
  for(let i=0;i<200;i++){const s=sparks[i];if(s){pos[i*3]=s.x;pos[i*3+1]=s.y;pos[i*3+2]=s.z;cl[i*3]=s.c.r;cl[i*3+1]=s.c.g;cl[i*3+2]=s.c.b;}else{pos[i*3+1]=-999;}}
  sparkGeo.attributes.position.needsUpdate=true;sparkGeo.attributes.color.needsUpdate=true;}

// skid marks : a ring of quads on the asphalt that the newest overwrite
const SKID_N=700,skidPos=new Float32Array(SKID_N*18),skidGeo=new THREE.BufferGeometry();skidGeo.setAttribute("position",new THREE.BufferAttribute(skidPos,3));
const skidMesh=new THREE.Mesh(skidGeo,new THREE.MeshBasicMaterial({color:0x101010,transparent:true,opacity:0.5,depthWrite:false,side:THREE.DoubleSide,
  polygonOffset:true,polygonOffsetFactor:-2,polygonOffsetUnits:-2}));skidMesh.frustumCulled=false;scene.add(skidMesh);
let skidI=0;const skidLast=[null,null];
function skidSeg(w,x,z){const L=skidLast[w];if(!L){skidLast[w]=[x,z];return;}const dx=x-L[0],dz=z-L[1],d=Math.hypot(dx,dz);if(d<0.6)return;skidLast[w]=[x,z];if(d>25)return;
  const nx=-dz/d*0.8,nz=dx/d*0.8,y=0.1,o=skidI*18,v=[L[0]-nx,y,L[1]-nz,L[0]+nx,y,L[1]+nz,x+nx,y,z+nz,L[0]-nx,y,L[1]-nz,x+nx,y,z+nz,x-nx,y,z-nz];
  skidPos.set(v,o);skidI=(skidI+1)%SKID_N;skidGeo.attributes.position.needsUpdate=true;}
// tyre smoke : soft round points that grow and fade
const SMOKE_N=180,smoke=[],smokeGeo=new THREE.BufferGeometry();
smokeGeo.setAttribute("position",new THREE.Float32BufferAttribute(new Float32Array(SMOKE_N*3),3));smokeGeo.setAttribute("a",new THREE.Float32BufferAttribute(new Float32Array(SMOKE_N*2),2));
const smokeMat=new THREE.ShaderMaterial({transparent:true,depthWrite:false,uniforms:{scale:{value:700}},
  vertexShader:"attribute vec2 a;varying float vA;uniform float scale;void main(){vA=a.x;vec4 mv=modelViewMatrix*vec4(position,1.0);gl_PointSize=a.y*scale/max(1.0,-mv.z);gl_Position=projectionMatrix*mv;}",
  fragmentShader:"varying float vA;void main(){vec2 c=gl_PointCoord-0.5;float r=dot(c,c)*4.0;if(r>1.0)discard;gl_FragColor=vec4(vec3(0.85),vA*(1.0-r));}"});
const smokePts=new THREE.Points(smokeGeo,smokeMat);smokePts.frustumCulled=false;smokePts.renderOrder=3;scene.add(smokePts);
function puff(x,z,vx,vz){if(smoke.length<SMOKE_N)smoke.push({x,y:1.5,z,vx:vx*0.25+(Math.random()-.5)*6,vz:vz*0.25+(Math.random()-.5)*6,life:1});}
function stepSmoke(dt){smokeMat.uniforms.scale.value=renderer.domElement.height/2/Math.tan(camera.fov*Math.PI/360);const pos=smokeGeo.attributes.position.array,a=smokeGeo.attributes.a.array;
  for(let i=smoke.length-1;i>=0;i--){const s=smoke[i];s.x+=s.vx*dt;s.z+=s.vz*dt;s.y+=5*dt;s.life-=dt*0.7;if(s.life<=0)smoke.splice(i,1);}
  for(let i=0;i<SMOKE_N;i++){const s=smoke[i];if(s){pos[i*3]=s.x;pos[i*3+1]=s.y;pos[i*3+2]=s.z;a[i*2]=0.38*s.life;a[i*2+1]=4+(1-s.life)*16;}else{pos[i*3+1]=-999;a[i*2]=0;}}
  smokeGeo.attributes.position.needsUpdate=true;smokeGeo.attributes.a.needsUpdate=true;}
// your own car's effects : rubber on the road , smoke , the engine
function carEffects(dt){
  const driving=layer===1&&(me.flags&0x80)&&me.obj&&me.obj.userData.kind==="car";
  engineSound(!!driving,carV,throttle,skid);
  if(!driving||skid<0.25){skidLast[0]=skidLast[1]=null;return;}
  const u=me.obj.userData,h=carHeading+drift,c=Math.cos(h),s=Math.sin(h),bx=-u.L*0.32,bz=u.W/2-0.4,vx=Math.cos(carHeading)*carV,vz=Math.sin(carHeading)*carV;
  for(let w=0;w<2;w++){const sz=w?-bz:bz,x=me.x+c*bx-s*sz,z=me.y+s*bx+c*sz;skidSeg(w,x,z);if(Math.random()<skid*0.9)puff(x,z,vx,vz);}
}
function updateRun(now){
  const el=$("run");runRing.visible=runBeam.visible=!!run;
  if(!run){el.style.display="none";return;}
  el.style.display="flex";runRing.position.set(run.x,1.4,run.y);runBeam.position.set(run.x,0,run.y);
  const dx=run.x-me.x,dy=run.y-me.y,d=Math.hypot(dx,dy),left=Math.max(0,(run.due-tick)/20);
  const tm=Math.floor(left/60)+":"+String(Math.floor(left%60)).padStart(2,"0");
  $("runtxt").innerHTML=`${run.kind?"to "+KIND_NAME[run.kind]:"across town"} · ${Math.round(d).toLocaleString()} units ${compass(dx,dy)} · <b style="color:${left<10?"#ff6b5a":"#e8e4da"}">${tm}</b> · $${run.pay}`;
  $("runarrow").style.transform=`rotate(${angDiff(Math.atan2(dy,dx),camMode==="top"?-Math.PI/2:camYaw)}rad)`;
  runRing.material.opacity=0.5+0.3*Math.sin(now/180);
}
const copLight=new THREE.PointLight(0xff2020,0,260,1.6);scene.add(copLight);
function stepCops(now,dt){
  const ph=Math.floor(now/140)%2;copRed.color.setHex(ph?0xff2020:0x3a0909);copBlue.color.setHex(ph?0x0c1440:0x2a5cff);
  let best=null,bd=1e9;
  for(const [id,o] of cops){
    if(now-o.seen>600){if(o.obj)scene.remove(o.obj);cops.delete(id);continue;}
    advance(o,now,dt);if(o.speed<5)o.ang=lerpAng(o.ang,o.heading,1-Math.exp(-dt*4));
    placeObj(o,id,now,false,dt);const d=Math.hypot(o.x-me.x,o.y-me.y);if(d<bd){bd=d;best=o;}}
  const n=nightAmount();
  if(best&&bd<260){copLight.position.set(best.x,14,best.y);copLight.color.setHex(ph?0xff2a2a:0x3060ff);copLight.intensity=(250+n*900);}else copLight.intensity=0;
  sirenSound(best?bd:1e9,!!(best&&(best.copState&COP_YOURS)));
}
function updateChase(now){
  if(chase&&now-chase.at>1600)chase=null;
  const el=$("chase");$("stars").classList.toggle("chased",!!chase);
  if(!chase){el.style.display="none";return;}
  el.style.display="block";
  const t=chase.seen?"they've got eyes on you · get out of sight":`they've lost sight of you · keep out of it <b>${chase.left}s</b>`;
  if(el.dataset.t!==t+chase.cops){el.dataset.t=t+chase.cops;$("chasetxt").innerHTML=t;$("chasen").textContent=chase.cops===1?"a police car":chase.cops+" police cars";}
  el.classList.toggle("seen",!!chase.seen);
}
let raceCount=0;
function updateRace(now){
  const el=$("race");
  const on=race&&(race.st===RACE_OPEN||race.st===RACE_ON);
  const mine=on&&racer&&(racer.in||racer.on);
  raceDots.forEach(d=>d.visible=false);
  if(!on){el.style.display="none";raceBeamChq.visible=raceBeamCp.visible=raceRing.visible=false;return;}
  // where to look : the start line before it goes , then ( for a racer ) the next checkpoint , the finish last
  const racing=mine&&racer.on,k=racing?racer.next:0,last=race.pts.length-1;
  if(race.st===RACE_ON&&!racing){                                      // somebody else's race : the finish
    const [fx,fy]=race.pts[last];raceBeamChq.visible=true;raceBeamCp.visible=false;raceBeamChq.position.set(fx,0,fy);raceRing.visible=false;
  }else{
    const [tx,ty]=race.pts[k],chq=k===0||k===last,r=k===0?RACE_START_R:45;
    raceBeamChq.visible=chq;raceBeamCp.visible=!chq;(chq?raceBeamChq:raceBeamCp).position.set(tx,0,ty);
    raceRing.visible=true;raceRing.position.set(tx,1.5,ty);raceRing.scale.setScalar(r);raceRing.material.color.setHex(chq?0xffffff:0xffd84a);
    raceRing.material.opacity=0.45+0.3*Math.sin(now/170);
    if(racing)for(let i=k+1,j=0;i<=last&&j<raceDots.length;i++,j++){raceDots[j].visible=true;raceDots[j].position.set(race.pts[i][0],1.3,race.pts[i][1]);}
  }
  el.style.display="flex";
  const [gx,gy]=race.st===RACE_ON&&!racing?race.pts[last]:race.pts[k],dx=gx-me.x,dy=gy-me.y,d=Math.hypot(dx,dy);
  raceBeamChq.material.opacity=0.55*clamp((d-60)/240,0.15,1);   // thin out up close : drivers park inside it
  const toGo=Math.max(0,(race.start-tick)/20),secs=Math.ceil(toGo);
  const clock=s=>Math.floor(s/60)+":"+String(Math.floor(s%60)).padStart(2,"0");
  let t,txt;
  if(race.st===RACE_OPEN){
    const atLine=layer===1&&Math.hypot(race.pts[0][0]-me.x,race.pts[0][1]-me.y)<=RACE_START_R;
    t=mine?"you're in · street race":"street race";
    txt=`goes in <b>${clock(toGo)}</b> · ${race.entrants} entered · `+(mine?(atLine?"stay on the line":"<b style='color:#ff6b5a'>get back to the line</b>")+" · G pulls out":
      atLine?`<b style="color:#7dde6a">G to enter · $${race.fee}</b>`:`${race.kind?KIND_NAME[race.kind]+" · ":""}${Math.round(d).toLocaleString()} units ${compass(dx,dy)} · $${race.fee} in , top 3 split the pot`);
    if(mine&&secs<=3&&secs>=1&&secs!==raceCount){raceCount=secs;big(String(secs),null,"#ffffff",700);beep(523,0.16);}
  }else if(racing){
    const n=last-1,el2=(tick-race.start)/20,left=Math.max(0,(race.end-tick)/20);
    t=k===last?"the finish":"checkpoint "+k+" of "+n;
    txt=`${Math.round(d).toLocaleString()} units ${compass(dx,dy)} · <b>${el2.toFixed(1)} s</b> · <span style="color:${left<10?"#ff6b5a":"#b8b2a3"}">${clock(left)} left</span>`;
  }else{
    t="street race on";txt=`${race.entrants} ${race.entrants===1?"racer":"racers"} out · the finish ${Math.round(d).toLocaleString()} units ${compass(dx,dy)}`+(mine&&racer.done?" · you're over the line":"");
  }
  if(el.dataset.t!==t+txt){el.dataset.t=t+txt;$("racet").textContent=t;$("racetxt").innerHTML=txt;}
  $("racearrow").style.transform=`rotate(${angDiff(Math.atan2(dy,dx),camMode==="top"?-Math.PI/2:camYaw)}rad)`;
  if(race.st!==RACE_OPEN)raceCount=0;
}
function raceToggle(){
  if(!race||race.st!==RACE_OPEN){say(race&&race.st===RACE_ON?"This race has gone. There'll be another in a couple of minutes.":"No race is taking entries right now. Watch the feed.",2200);return;}
  if(racer&&racer.in){send(frame(C_RACE,[["u8",0]]));return;}
  if(layer!==1){say("Races are in a car. Get in first (F), then pull up at the start line.");return;}
  send(frame(C_RACE,[["u8",1]]));}
function updateSpeedo(){const el=$("speedo"),on=layer===1&&!!(me.flags&0x80);el.style.display=on?"block":"none";if(!on)return;
  const kmh=Math.round(Math.abs(carV)*0.617),t=`${kmh}<small> km/h${carV<-1?" · R":""}</small>`;if(el.dataset.t!==t){el.dataset.t=t;$("kmh").innerHTML=t;}
  $("bar").style.width=clamp(Math.abs(carV),0,100)+"%";}

// ---------------------------------------------------------------- input
const keys=new Set();
function send(f){if(ws&&ws.readyState===1)ws.send(f);}
let camYaw=-Math.PI/2,camPitch=+(Q.get("pitch")||0.38),camDist=+(Q.get("dist")||80),camMode=Q.get("cam")==="top"?"top":"chase",dragging=false,lastDrag=0,carHeading=0;
let sentDir=[0,0],lastMoveAt=0,stickDir=null;
// what the keys ask for on foot , in world terms , relative to the camera ( in a car , drive() )
function wantDir(){
  if(demo&&demo.dir)return demo.dir;
  const k=c=>keys.has(c);let f=(k("w")||k("arrowup")?1:0)-(k("s")||k("arrowdown")?1:0),s=(k("d")||k("arrowright")?1:0)-(k("a")||k("arrowleft")?1:0);
  if(stickDir){f=-stickDir[1];s=stickDir[0];}
  if(f===0&&s===0)return [0,0];
  const yaw=camMode==="top"?-Math.PI/2:camYaw,fx=Math.cos(yaw),fy=Math.sin(yaw),rx=-fy,ry=fx;
  const dx=fx*f+rx*s,dy=fy*f+ry*s,l=Math.hypot(dx,dy);
  return [dx/l,dy/l];
}
function syncMove(now){
  let d=wantDir();
  if((d[0]!==0||d[1]!==0)&&van){const n=Math.hypot(d[0],d[1]),here=vis||[me.x,me.y];if(vanBlocks(here[0],here[1],d[0]/n,d[1]/n,2.5))d=[0,0];}
  const stop=d[0]===0&&d[1]===0,wasStop=sentDir[0]===0&&sentDir[1]===0;
  if(stop&&wasStop)return;
  const turned=stop!==wasStop||Math.abs(angDiff(Math.atan2(d[1],d[0]),Math.atan2(sentDir[1],sentDir[0])))>0.035;
  if(!turned)return;
  if(stop!==wasStop||now-lastMoveAt>=50)sendMove(d,now);
}
// T : tip the police off about the nearest player within 150 with a star or more
let lastTip=-1e9,tipTarget=0;
function findTipTarget(){let best=0,bd=150;
  for(const [id,o] of others){const m=(o.flags>>4)&7;if(m<1||m>5)continue;const d=Math.hypot(o.x-me.x,o.y-me.y);if(d<bd){bd=d;best=id;}}
  return best;}
function tipOff(){if(!tipTarget){say("Nobody with stars near enough to tip the police off about.",1800);return;}
  if(performance.now()-lastTip<20000){say("Give it a rest. One tip every 20 seconds.",1600);return;}
  send(frame(C_TIP,[["u32",tipTarget]]));}
function honk(){if(layer!==1){say("The horn's in the car.",1200);return;}send(frame(C_HORN,[]));}
function runToggle(){if(run){send(frame(C_RUN,[["u8",0]]));return;}if(layer!==1){say("Dale's runs are by car. Get in first (F).");return;}send(frame(C_RUN,[["u8",1]]));}
function hustle(){const now=performance.now();if(now-lastUseAt<1000)return;lastUseAt=now;send(frame(C_USE,[["u32",useSeq++]]));}
function carToggle(){if(layer===0&&jackTarget){send(frame(C_JACK,[["u32",jackTarget]]));return;}if(!myCar&&layer===0){say("You need wheels first. Press B for Dale's lot.");return;}send(frame(C_LAYER,[["u32",layerSeq++],["u8",layer?0:1]]));}
const chatBox=$("chat"),chatIn=$("chatin");
addEventListener("keydown",e=>{
  if(!joined)return;audioInit();
  if(chatBox.style.display==="block"){
    if(e.key==="Enter"){const t=chatIn.value.trim();if(t)send(frame(C_CHAT,[["str",t]]));chatIn.value="";chatBox.style.display="none";chatIn.blur();}
    else if(e.key==="Escape"){chatBox.style.display="none";chatIn.blur();}
    return;}
  const k=e.key.toLowerCase();
  if(k==="escape"){toggleLot(false);toggleGuns(false);showMap=false;return;}
  if($("guns").style.display==="block"&&k>="1"&&k<="6"){buyGun(+k);return;}
  if($("lot").style.display==="block"&&k>="1"&&k<="8"){buy(+k);return;}
  if($("lot").style.display!=="block"&&k>="1"&&k<="7"){selectGun(+k-1);return;}
  if(k==="c"){toggleGuns();return;}
  if(k==="r"&&layer===0){if(!e.repeat)reload();return;}
  if(k==="z"||(k==="shift"&&layer===0)){zoomed=myWeapon>0;return;}
  if(k==="enter"){chatBox.style.display="block";chatIn.focus();keys.clear();e.preventDefault();return;}
  if(k===" "&&layer===1){keys.add(k);e.preventDefault();return;}   // the handbrake
  if(k===" "||k==="e"){hustle();e.preventDefault();return;}
  if(k==="h"){if(!e.repeat)honk();return;}
  if(k==="r"){if(!e.repeat)runToggle();return;}
  if(k==="t"){if(!e.repeat)tipOff();return;}
  if(k==="g"){if(!e.repeat)raceToggle();return;}
  if(k==="k"){if(!e.repeat)stashMove(1);return;}
  if(k==="l"){if(!e.repeat)stashMove(0);return;}
  if(k==="f"){if(!e.repeat)carToggle();return;}
  if(k==="b"){toggleGuns(false);toggleLot();return;}
  if(k==="m"){showMap=!showMap;return;}
  if(k==="v"){camMode=camMode==="chase"?"top":"chase";say(camMode==="top"?"camera: overhead":"camera: behind you",1200);return;}
  if(k==="n"){soundOn=!soundOn;soundGain();say(soundOn?"sound on":"sound off",1200);return;}
  if(k==="q"){camYaw-=0.15;return;}
  keys.add(k);if(k.startsWith("arrow"))e.preventDefault();});
addEventListener("keyup",e=>{const k=e.key.toLowerCase();if(k==="z"||k==="shift")zoomed=false;keys.delete(k);});
addEventListener("blur",()=>{keys.clear();trigger=false;zoomed=false;});
const cv=$("c");
let dragX=0,dragY=0,dragId=null;
let pressX=0,pressY=0;
cv.addEventListener("contextmenu",e=>e.preventDefault());
cv.addEventListener("pointerdown",e=>{if(joined)audioInit();if(e.pointerType==="touch"&&e.target!==cv)return;
  if(e.pointerType==="mouse"){aimX=e.clientX;aimY=e.clientY;pressX=e.clientX;pressY=e.clientY;
    if(e.button===0&&myWeapon&&layer===0&&joined){trigger=true;fire();return;}}
  dragging=true;dragId=e.pointerId;dragX=e.clientX;dragY=e.clientY;cv.setPointerCapture(e.pointerId);});
cv.addEventListener("pointermove",e=>{if(e.pointerType==="mouse"){aimX=e.clientX;aimY=e.clientY;}if(!dragging||e.pointerId!==dragId)return;const dx=e.clientX-dragX,dy=e.clientY-dragY;dragX=e.clientX;dragY=e.clientY;
  camYaw+=dx*0.0055;camPitch=clamp(camPitch+dy*0.004,0.08,1.35);lastDrag=performance.now();});
cv.addEventListener("pointerup",e=>{if(e.pointerType==="mouse"&&e.button===0){trigger=false;
    if(joined&&!myWeapon&&layer===0&&Math.hypot(e.clientX-pressX,e.clientY-pressY)<5)fire();}
  if(e.pointerId===dragId){dragging=false;dragId=null;}});
addEventListener("wheel",e=>{camDist=clamp(camDist*(e.deltaY>0?1.1:0.9),30,420);},{passive:true});
const stick=$("stick");
if("ontouchstart" in window){$("touch").style.display="block";$("help").style.display="none";}
stick.addEventListener("touchmove",e=>{const r=stick.getBoundingClientRect(),t=e.touches[0];
  const dx=t.clientX-(r.left+r.width/2),dy=t.clientY-(r.top+r.height/2),l=Math.hypot(dx,dy);
  stickDir=l<10?[0,0]:[dx/l,dy/l];e.preventDefault();},{passive:false});
stick.addEventListener("touchend",()=>{stickDir=null;});
$("thustle").addEventListener("touchstart",e=>{hustle();e.preventDefault();},{passive:false});
$("tcar").addEventListener("touchstart",e=>{carToggle();e.preventDefault();},{passive:false});
$("tlot").addEventListener("touchstart",e=>{toggleLot();e.preventDefault();},{passive:false});
$("thorn").addEventListener("touchstart",e=>{audioInit();honk();e.preventDefault();},{passive:false});
$("trun").addEventListener("touchstart",e=>{runToggle();e.preventDefault();},{passive:false});
$("gunlist").addEventListener("click",e=>{const b=e.target.closest("button");if(b&&!b.disabled)buyGun(+b.dataset.gun);});
$("tfire").addEventListener("touchstart",e=>{audioInit();trigger=false;fire(nearestAngle());e.preventDefault();},{passive:false});
$("tgun").addEventListener("touchstart",e=>{for(let i=1;i<=7;i++){const w=(myWeapon+i)%7;if(owned&(1<<w)){selectGun(w);break;}}e.preventDefault();},{passive:false});
$("tshop").addEventListener("touchstart",e=>{toggleGuns();e.preventDefault();},{passive:false});
$("trace").addEventListener("touchstart",e=>{audioInit();raceToggle();e.preventDefault();},{passive:false});
$("tlock").addEventListener("touchstart",e=>{stashMove(cash>0&&!(stars(me.flags)>0&&stars(me.flags)<=5)?1:0);e.preventDefault();},{passive:false});
$("to2d").href="2d.html"+location.search;

function join(n){$("join").style.display="none";joined=true;play("ui",0.01);audioInit();connect(n);cv.focus();}
$("jf").addEventListener("submit",e=>{e.preventDefault();join($("name").value.trim()||"parolee");});
$("name").focus();

// ?demo : it plays itself , for trying the driving on a box with no keyboard ( run the server with START_CASH=300
// or more ) : buys the Compact , walks to the nearest street , gets in , takes a run and drives about
const demo=Q.get("demo")?{phase:0,path:null,t0:0,lt:0}:null;
function demoStep(now){
  if(!demo||!P.on||!terr||!joined)return;
  if(Q.get("demo")==="job"){ // ?demo=job : walk into the job and stay there ( for watching a crowd )
    const goalOk=c=>Math.hypot((c%GRID)*CELL+12.5-hot.x,((c/GRID)|0)*CELL+12.5-hot.y)<hot.r*0.35;
    if(!demo.path||demo.hx!==hot.x){demo.hx=hot.x;const start=cellOf(me.y)*GRID+cellOf(me.x),prev=new Int32Array(GRID*GRID).fill(-1),q=[start];prev[start]=start;let goal=start;
      for(let h=0;h<q.length;h++){const c=q[h];if(goalOk(c)){goal=c;break;}const cx=c%GRID,cy=(c/GRID)|0;
        for(const [dx,dy] of [[1,0],[-1,0],[0,1],[0,-1]]){const nx=cx+dx,ny=cy+dy,n=ny*GRID+nx;if(nx>=0&&ny>=0&&nx<GRID&&ny<GRID&&prev[n]<0&&(terr[n]&1)){prev[n]=c;q.push(n);}}}
      const path=[];for(let c=goal;c!==start;c=prev[c])path.push(c);demo.path=path.reverse();}
    const c=demo.path[0];if(c===undefined){demo.dir=[0,0];return;}
    const dx=(c%GRID)*CELL+12.5-me.x,dy=((c/GRID)|0)*CELL+12.5-me.y,d=Math.hypot(dx,dy);if(d<4){demo.path.shift();return;}demo.dir=[dx/d,dy/d];return;}
  if(demo.phase===0&&Q.get("demo")==="cops"&&!demo.chased){if(chase)demo.chased=1;else hustle();return;}   // ?demo=cops : draw the police first
  if(demo.phase===0){if(now-demo.lt>1000){demo.lt=now;if(myCar)demo.phase=1;else send(frame(C_BUY,[["u8",1]]));}return;}
  if(demo.phase===1){const start=cellOf(me.y)*GRID+cellOf(me.x),prev=new Int32Array(GRID*GRID).fill(-1),q=[start];prev[start]=start;let goal=start;
    for(let h=0;h<q.length;h++){const c=q[h];if(terr[c]&2){goal=c;break;}const cx=c%GRID,cy=(c/GRID)|0;
      for(const [dx,dy] of [[1,0],[-1,0],[0,1],[0,-1]]){const nx=cx+dx,ny=cy+dy,n=ny*GRID+nx;if(nx>=0&&ny>=0&&nx<GRID&&ny<GRID&&prev[n]<0&&(terr[n]&1)){prev[n]=c;q.push(n);}}}
    const path=[];for(let c=goal;c!==start;c=prev[c])path.push(c);demo.path=path.reverse();demo.phase=2;return;}
  if(demo.phase===2){
    if(layer===1){demo.phase=3;demo.t0=now;demo.dir=null;return;}
    const c=demo.path[0];
    if(c===undefined){demo.dir=[0,0];if(now-demo.lt>400){demo.lt=now;send(frame(C_LAYER,[["u32",layerSeq++],["u8",1]]));}return;}
    const dx=(c%GRID)*CELL+12.5-me.x,dy=((c/GRID)|0)*CELL+12.5-me.y,d=Math.hypot(dx,dy);if(d<4){demo.path.shift();return;}demo.dir=[dx/d,dy/d];return;}
  const t=(now-demo.t0)/1000;keys.add("w");
  if(t>1&&!demo.ran){demo.ran=1;runToggle();}
  if(t>2.5&&!demo.honked){demo.honked=1;honk();}
  const ph=Math.floor(t/2.2)%5;for(const k of ["a","d"," "])keys.delete(k);
  if(ph===1)keys.add("d");else if(ph===3){keys.add("a");if((t%2.2)>1.2)keys.add(" ");}
}

// ---------------------------------------------------------------- per frame
const tmpV=new THREE.Vector3();
function nightAmount(){if(Q.get("night"))return clamp(+Q.get("night"),0,1);const t=(Date.now()/1000%1200)/1200;return clamp(Math.cos(t*6.2832)*0.9+0.35,0,1);}
function sky(n){ // day -> dusk -> night
  const c=SKY_DAY.clone();if(n<0.5)c.lerp(SKY_DUSK,n*1.2);else c.copy(SKY_DUSK).lerp(SKY_NIGHT,(n-0.5)*2);return c;}
let lampTimer=0;
function lighting(n,tx,tz,dt){
  const c=sky(n);scene.background.copy(c);scene.fog.color.copy(c);
  hemi.intensity=1.15-0.85*n;hemi.color.setRGB(0.9-0.4*n,0.93-0.35*n,1);
  sun.intensity=2.6*(1-n)+0.15;sun.color.setRGB(1,0.95-0.25*n,0.84-0.2*n);
  sun.position.set(tx+360,900,tz+250);sun.target.position.set(tx,0,tz);
  const dark=Math.pow(clamp((n-0.45)/0.55,0,1),1.4);       // windows and lamps come on once it is properly dark
  M.facade.emissiveIntensity=dark*1.1;M.tower.emissiveIntensity=dark*1.25;M.lamp.emissiveIntensity=0.15+dark*2.2;
  headMat.emissiveIntensity=0.4+n*2;tailMat.emissiveIntensity=0.5+n*1.5;for(const s of signs)s.material.emissiveIntensity=n*0.8;
  lampTimer-=dt;
  if(lampTimer<=0){lampTimer=0.3;
    if(n>0.05&&lamps.length){const near=lamps.map(l=>[(l[0]-tx)**2+(l[2]-tz)**2,l]).sort((a,b)=>a[0]-b[0]);
      for(let i=0;i<LAMP_LIGHTS;i++){const l=near[i];if(l)lampLights[i].position.set(l[1][0],l[1][1],l[1][2]);}}}
  for(const l of lampLights)l.intensity=dark*600;
}
function placeObj(o,id,now,mine,dt){
  const driving=(o.flags&0x80)!==0,want=o.cop?"cop":driving?"car"+((o.flags&7)+1):"ped"+(o.flags&7);
  if(!mine){if(o.obj){scene.remove(o.obj);o.obj=null;o.objKey="";}
    if(o.cop||driving){o.gy=0;fleetAdd(o,now,dt);return;}
    const gy=groundY(o.x,o.y);o.gy=o.gy===undefined?gy:o.gy+(gy-o.gy)*0.3;
    cSph.center.set(o.x,o.gy+5,o.y);if(cFr.intersectsSphere(cSph))crowdAdd(o,id,now);return;}
  if(!o.obj||o.objKey!==want){if(o.obj)scene.remove(o.obj);
    o.obj=o.cop?makeCopCar():driving?makeCar((o.flags&7)+1):makePed(id,o.flags&7);o.objKey=want;scene.add(o.obj);}
  const gy=driving?0:groundY(o.x,o.y);o.gy=o.gy===undefined?gy:o.gy+(gy-o.gy)*0.3;
  o.obj.position.set(o.x,o.gy,o.y);
  const ang=mine&&driving?carHeading+drift:o.ang;o.obj.rotation.y=-ang;
  const grow=Math.min(1,(now-o.born)/250);o.obj.scale.setScalar(0.2+0.8*grow);
  const u=o.obj.userData;
  if(u.kind==="ped"){const sw=Math.sin(o.step)*Math.min(1,o.speed/60)*0.7;u.l1.rotation.z=sw;u.l2.rotation.z=-sw;u.a1.rotation.z=-sw*0.8;u.a2.rotation.z=sw*0.8;
    u.ring.visible=(o.flags&8)!==0;if(u.ring.visible)u.ring.rotation.y=now/200;}
  else{ // wheels roll and the fronts steer , the body leans out of corners and dips under the brakes
    const v=mine?carV:o.speed,yr=mine?carYawRate:o.yawRate||0,acc=mine?carAccel:0;
    for(const w of u.spins)w.rotation.z-=v*dt/2.3;
    const steer=mine?carSteer*0.5:clamp(yr*0.3,-0.5,0.5);u.wheels[0].rotation.y=u.wheels[1].rotation.y=-steer;
    const k=1-Math.exp(-dt*6);u.roll+=(clamp(-yr*Math.abs(v)*0.0011,-0.09,0.09)-u.roll)*k;u.pitch+=(clamp(acc*0.0009,-0.06,0.04)-u.pitch)*k;
    u.body.rotation.x=u.roll;u.body.rotation.z=u.pitch;
    if(mine){ // brake lights , reversing lights
      if(!u.tail){u.tail=tailMat.clone();o.obj.traverse(m=>{if(m.name==="tail")m.material=u.tail;});}
      u.tail.emissive.setHex(carV<-1?0xfff2e0:0xff2010);u.tail.emissiveIntensity=braking||carV<-1?3:tailMat.emissiveIntensity;}
  }
}
// Name tags : at most LABEL_MAX , the nearest , and before them anyone who matters : stars , busted , just scored ,
// hurt , knocked out , talking , honking , the one T would tip off , the one F would jack. A crowd of 400 name tags
// is a wall nobody can read , and moving them costs more than drawing the crowd.
const LABEL_MAX=40,lblPick=[];
function pickLabels(now){
  let k=0;
  for(const [id,o] of others){o.lbl=false;const d=Math.hypot(o.x-me.x,o.y-me.y);if(d>360)continue;
    const pri=((o.flags>>4)&7)||(o.bubble&&now<o.bubbleUntil)||o.hornUntil>now||id===tipTarget||id===jackTarget||(koUntil.get(id)||0)>now||(hpOf.get(id)??100)<100;
    let e=lblPick[k];if(!e)e=lblPick[k]={key:0,o:null};e.key=pri?d-1e4:d;e.o=o;k++;}
  lblPick.length=k;if(k>LABEL_MAX)lblPick.sort((a,b)=>a.key-b.key);
  for(let i=0;i<k&&i<LABEL_MAX;i++)lblPick[i].o.lbl=true;
  for(const e of lblPick)e.o=null;}
function label(o,id,now,mine){
  if(!mine&&!o.lbl){if(o.el&&o.el.style.display!=="none")o.el.style.display="none";return;}
  if(!o.el){o.el=document.createElement("div");o.el.className="lb"+(mine?" me":"");$("labels").appendChild(o.el);o.html="";}
  const top=(o.flags&0x80)?14:13.5;tmpV.set(o.x,(o.gy||0)+top,o.y).project(camera);
  const dist=Math.hypot(camera.position.x-o.x,camera.position.z-o.y);
  if(tmpV.z>1||tmpV.z<-1||dist>360){o.el.style.display="none";return;}
  o.el.style.display="block";
  const sx=(tmpV.x*0.5+0.5)*innerWidth,sy=(-tmpV.y*0.5+0.5)*innerHeight,s=clamp(90/dist,0.55,1.25);
  const f=o.flags,mark=(f>>4)&7;let mk="";
  if(mark>=1&&mark<=5)mk=`<span class="mk">${"★".repeat(mark)}</span>`;else if(mark===6)mk='<span class="mk busted">BUSTED</span>';else if(mark===7)mk='<span class="mk score">$</span>';
  const bb=(o.bubble&&now<o.bubbleUntil?`<span class="bb">${esc(o.bubble)}</span>`:"")+(o.hornUntil>now?'<span class="mk honk">HONK!</span>':"");
  const tip=!mine&&id===tipTarget&&now-lastTip>20000?'<span class="mk tip">T · tip off the police</span>':"";
  const hp=mine?myHp:hpOf.get(id)??100;
  if((koUntil.get(id)||0)>now)mk='<span class="mk busted">KNOCKED OUT</span>';
  const bar=o.cop?"":`<span class="hp"><i style="width:${hp}%;background:${hpColor(hp)}"></i></span>`;
  const html=bb+mk+esc(names.get(id)||"")+tip+bar;if(html!==o.html){o.el.innerHTML=html;o.html=html;}
  o.el.style.transform=`translate(${sx}px,${sy}px) translate(-50%,-100%) scale(${s})`;
}
// the camera behind the player , over whatever would stand between them
let camEffPitch=camPitch,camEffDist=camDist,zoomAhead=0;
function blocked(tx,ty,tz,yaw,pitch,dist){if(!topAt)return 0;const hd=Math.cos(pitch),vd=Math.sin(pitch);
  for(let s=8;s<dist;s+=5){const x=tx-Math.cos(yaw)*hd*s,z=tz-Math.sin(yaw)*hd*s,cx=Math.floor(x/CELL),cz=Math.floor(z/CELL);
    if(cx<0||cz<0||cx>=GRID||cz>=GRID)return 0;if(topAt[cz*GRID+cx]>ty+vd*s-3)return s;}return 0;}
function placeCamera(tx,ty,tz,dt,now){
  const power=zoomed&&layer===0?GUNS[myWeapon].zoom:1,ahead=(power-1)*38;
  zoomAhead+=(ahead-zoomAhead)*(1-Math.exp(-dt*10));
  if(camMode==="top"){const d=camDist*3.2/Math.sqrt(power);camera.position.set(tx,ty+d*0.9,tz+d*0.45);camera.lookAt(tx,ty,tz);
    if(Math.abs(camera.fov-55)>0.05){camera.fov=55;camera.updateProjectionMatrix();}return;}
  const driving=layer===1&&(me.flags&0x80);
  if(driving&&!dragging&&now-lastDrag>1500&&carV>8)camYaw=lerpAng(camYaw,carHeading+drift*0.5,1-Math.exp(-dt*3.2));
  const fov=(55+(driving?10*clamp(Math.abs(carV)/100,0,1):0))/power;if(Math.abs(camera.fov-fov)>0.05){camera.fov+=(fov-camera.fov)*(1-Math.exp(-dt*(power>1?9:5)));camera.updateProjectionMatrix();}
  // a building in the way : the least change that clears it , a little higher , a little closer , or both
  let pitch=camPitch,dist=camDist,best=1e9;
  for(let p=camPitch;p<=1.25;p+=0.07){const b=blocked(tx,ty,tz,camYaw,p,camDist),d=b?Math.max(14,b-6):camDist,cost=(camDist-d)+(p-camPitch)*70;
    if(cost<best){best=cost;pitch=p;dist=d;}if(!b)break;}
  const k=1-Math.exp(-dt*5);camEffPitch+=(pitch-camEffPitch)*k;camEffDist+=(dist-camEffDist)*(dist<camEffDist?Math.min(1,k*3):k);
  const hd=Math.cos(camEffPitch),vd=Math.sin(camEffPitch);
  camera.position.set(tx-Math.cos(camYaw)*hd*camEffDist,ty+vd*camEffDist+3,tz-Math.sin(camYaw)*hd*camEffDist);
  camera.lookAt(tx+Math.cos(camYaw)*zoomAhead,ty+4,tz+Math.sin(camYaw)*zoomAhead);
  if(shake>0.01){const a=shake*shake*3;camera.position.x+=(Math.random()-.5)*a;camera.position.y+=(Math.random()-.5)*a;camera.position.z+=(Math.random()-.5)*a;}
  shake*=Math.exp(-dt*6);
}
const mctx=$("mini").getContext("2d");
function drawMini(now){
  const big=showMap,m=big?Math.min(innerWidth,innerHeight)-120:180,dpr=Math.min(2,devicePixelRatio||1),c=$("mini");
  if(c.width!==Math.round((m+8)*dpr)){c.width=c.height=Math.round((m+8)*dpr);c.style.width=c.style.height=(m+8)+"px";}
  c.style.right=big?((innerWidth-m-8)/2)+"px":"14px";c.style.bottom=big?((innerHeight-m-8)/2)+"px":"14px";
  const g=mctx;g.setTransform(dpr,0,0,dpr,0,0);g.fillStyle="#14171ee6";g.fillRect(0,0,m+8,m+8);
  if(mini){g.imageSmoothingEnabled=true;g.drawImage(mini,4,4,m,m);}
  const sc=m/WORLD;
  g.fillStyle="#ffcf6b";g.globalAlpha=0.45+0.3*Math.sin(now/250);g.beginPath();g.arc(4+hot.x*sc,4+hot.y*sc,Math.max(4,hot.r*sc),0,7);g.fill();g.globalAlpha=1;
  {const ph=Math.floor(now/200)%2;for(const o of cops.values()){g.fillStyle=(ph^(o.copState&1))?"#ff3b3b":"#4d7dff";g.fillRect(2+o.x*sc,2+o.y*sc,big?5:4,big?5:4);}}
  g.fillStyle="#ff4fb8";for(const sh of shops){g.fillRect(4+sh.cx*sc-2.5,4+sh.cz*sc-2.5,5,5);}
  if(race&&(race.st===RACE_OPEN||race.st===RACE_ON)){const racing=racer&&racer.on,ph=Math.floor(now/250)%2;
    const show=race.st===RACE_OPEN?[0]:racing?[racer.next]:[race.pts.length-1];
    if(racing)for(let i=racer.next+1;i<race.pts.length;i++){g.fillStyle="#ffd84a66";g.fillRect(4+race.pts[i][0]*sc-2,4+race.pts[i][1]*sc-2,4,4);}
    for(const i of show){const [x,y]=race.pts[i],s=big?9:7,chq=i===0||i===race.pts.length-1;
      g.fillStyle=chq?(ph?"#fff":"#111"):"#ffd84a";g.fillRect(4+x*sc-s/2,4+y*sc-s/2,s,s);g.strokeStyle=chq?(ph?"#111":"#fff"):"#000";g.strokeRect(4+x*sc-s/2,4+y*sc-s/2,s,s);}}
  g.fillStyle="#b6ff4a";for(const o of ordnance.values())if(o.kind===1)g.fillRect(4+o.x*sc-2,4+o.y*sc-2,big?5:4,big?5:4);
  g.fillStyle="#ffd54a";for(const o of ordnance.values())if(o.kind===3||o.kind===4)g.fillRect(4+o.x*sc-2,4+o.y*sc-2,big?5:4,big?5:4);
  g.fillStyle="#4dffb0";for(const l of lockups){g.fillRect(4+l.x*sc-2.5,4+l.y*sc-2.5,5,5);}
  if(van&&vanEnt){const ph=Math.floor(now/250)%2,s=big?9:7,open=van.st===VAN_CRACKED;
    if(!open){g.strokeStyle="#4da3ff";g.lineWidth=1.5;g.beginPath();g.arc(4+van.to[0]*sc,4+van.to[1]*sc,big?6:4,0,7);g.stroke();}
    g.fillStyle=open?(ph?"#ffd54a":"#ff8a3a"):(ph?"#4da3ff":"#e8f2ff");g.fillRect(4+vanEnt.x*sc-s/2,4+vanEnt.y*sc-s/2,s,s);g.strokeStyle="#000";g.strokeRect(4+vanEnt.x*sc-s/2,4+vanEnt.y*sc-s/2,s,s);}
  if(run){g.fillStyle="#5dff8a";g.globalAlpha=0.6+0.4*Math.sin(now/150);g.beginPath();g.arc(4+run.x*sc,4+run.y*sc,big?6:4,0,7);g.fill();g.globalAlpha=1;}
  const px=4+me.x*sc,py=4+me.y*sc,a=camMode==="top"?-Math.PI/2:camYaw;
  g.fillStyle="#fff";g.save();g.translate(px,py);g.rotate(a);g.beginPath();g.moveTo(7,0);g.lineTo(-4,-4.5);g.lineTo(-2,0);g.lineTo(-4,4.5);g.fill();g.restore();
  g.strokeStyle="#3a3f4c";g.strokeRect(0.5,0.5,m+7,m+7);
  if(big){g.font="12px system-ui";g.fillStyle="#e8e4da";g.fillText("the city of Out on Parole · M closes",10,20);}
}
let last=performance.now();
// ?perf=1 : what drawing and the network cost , twice a second : frames a second , the frame's own time ( the
// script and handing the frame to WebGL ) , draw calls , players in view , and what came in over the socket
const PERF=Q.get("perf")?{t0:0,frames:0,ms:0,worst:0,bytes:0,msgs:0,recs:0,decode:0,ents:0,ren:0,el:null}:null;
function perfFrame(now,tf){
  const P_=PERF,ms=performance.now()-tf;P_.frames++;P_.ms+=ms;if(ms>P_.worst)P_.worst=ms;
  if(!P_.t0){P_.t0=now;return;}const el_=now-P_.t0;if(el_<1000)return;
  if(!P_.el){P_.el=document.createElement("div");P_.el.id="perf";P_.el.style.cssText="position:fixed;left:14px;top:120px;z-index:50;background:#000c;color:#cfe;font:12px/1.45 ui-monospace,monospace;padding:6px 9px;border-radius:6px;white-space:pre;pointer-events:none";document.body.appendChild(P_.el);}
  let peds=0,cars=0,shown=0;for(const o of others.values()){if(o.flags&0x80)cars++;else peds++;if(o.el&&o.el.style.display!=="none")shown++;}
  const r=renderer.info.render,s=el_/1000;
  P_.el.textContent=`${(P_.frames/s).toFixed(0)} fps · frame ${(P_.ms/P_.frames).toFixed(1)} ms (worst ${P_.worst.toFixed(1)})\n`+
    `  players ${(P_.ents/P_.frames).toFixed(1)} ms · render ${(P_.ren/P_.frames).toFixed(1)} ms · rest ${((P_.ms-P_.ents-P_.ren)/P_.frames).toFixed(1)} ms\n`+
    `draw calls ${r.calls} · triangles ${(r.triangles/1000).toFixed(0)}k\n`+
    `in view ${others.size} (${peds} on foot, ${cars} cars) · on screen ${CROWD.n} + ${FLEET.n} cars · labels ${shown}\n`+
    `net ${(P_.bytes/1024/s).toFixed(1)} KB/s · ${(P_.msgs/s).toFixed(0)} msgs/s · ${(P_.recs/s).toFixed(0)} records/s · decode ${(P_.decode/s).toFixed(1)} ms/s`;
  window.PERF_LAST={fps:P_.frames/s,frameMs:P_.ms/P_.frames,worst:P_.worst,calls:r.calls,tris:r.triangles,inView:others.size,peds,cars,shown,kbps:P_.bytes/1024/s,msgs:P_.msgs/s,recs:P_.recs/s,decode:P_.decode/s};
  P_.t0=now;P_.frames=0;P_.ms=0;P_.worst=0;P_.bytes=0;P_.msgs=0;P_.recs=0;P_.decode=0;P_.ents=0;P_.ren=0;}
function loop(now){
  const dt=Math.min(0.1,(now-last)/1000);last=now;const tf=PERF?performance.now():0;
  demoStep(now);
  tipTarget=joined?findTipTarget():0;
  if(joined){if(layer===1)drive(now,dt);else syncMove(now);}
  for(const [id,o] of others){if(now-o.seen>3000){drop(id);continue;}advance(o,now,dt);}
  advanceMe(now,dt);
  const n=nightAmount(),ty=(me.gy||0)+7;
  const tp=PERF?performance.now():0;
  crowdBegin(others.size);fleetBegin();
  for(const [id,o] of others)placeObj(o,id,now,false,dt);
  crowdEnd();
  pickLabels(now);
  for(const [id,o] of others)label(o,id,now,false);
  if(PERF)PERF.ents+=performance.now()-tp;
  if(myId){placeObj(me,myId,now,true,dt);}
  placeCamera(me.x,ty,me.y,dt,now);
  if(myId)label(me,myId,now,true);
  lighting(n,me.x,me.y,dt);
  // headlights from your own car at night
  const driving=myId&&(me.flags&0x80);
  headLight.intensity=driving?n*900:0;
  if(driving){headLight.position.set(me.x+Math.cos(carHeading)*12,6,me.y+Math.sin(carHeading)*12);headLight.target.position.set(me.x+Math.cos(carHeading)*80,0,me.y+Math.sin(carHeading)*80);}
  // the job
  const pulse=0.5+0.5*Math.sin(now/300);jobRing.position.set(hot.x,1.3,hot.y);jobDisc.position.set(hot.x,1.25,hot.y);jobBeam.position.set(hot.x,0,hot.y);
  jobRing.scale.setScalar(hot.r/200);jobDisc.scale.setScalar(hot.r/200);jobRing.material.opacity=0.35+0.3*pulse;jobBeam.material.opacity=0.10+0.08*pulse+0.1*n;
  const dx=hot.x-me.x,dy=hot.y-me.y,d=Math.hypot(dx,dy),inJob=d<=hot.r;
  $("jobtxt").innerHTML=inJob?`<b style="color:#7dde6a">ON THE JOB</b> · triple cash · more heat`:`in ${jobKind?KIND_NAME[jobKind]:"the city"} · ${Math.round(d).toLocaleString()} units ${compass(dx,dy)}`;
  const rel=angDiff(Math.atan2(dy,dx),camMode==="top"?-Math.PI/2:camYaw);$("arrow").style.transform=`rotate(${rel}rad)`;$("arrow").style.opacity=inJob?0.3:1;
  stepCops(now,dt);fleetEnd();stepVan(now,dt);updateVanHud(now);updateJack();
  stepSparks(dt);stepSmoke(dt);carEffects(dt);updateRun(now);updateRace(now);updateSpeedo();updateChase(now);updateArms(now,dt);
  drawMini(now);
  const tr=PERF?performance.now():0;
  renderer.render(scene,camera);
  if(PERF){PERF.ren+=performance.now()-tr;perfFrame(now,tf);}
  requestAnimationFrame(loop);
}

// ---------------------------------------------------------------- start : build the city , then let them in
if(VIEW){ // synchronously , so the first frame is drawn before the page's load event
  const x=new XMLHttpRequest();x.open("GET","city.json",false);x.send();buildCity(JSON.parse(x.responseText));jobKind=districtAt(hot.x,hot.y);
  me.x=me.px=me.tx=VIEW[0];me.y=me.py=me.ty=VIEW[1];if(VIEW.length>2)camYaw=VIEW[2];myId=1;names.set(1,"you");
  $("join").style.display="none";$("go").disabled=false;
  const n=+(Q.get("crowd")||0);
  const dense=Q.get("dense"),jam=dense==="cars"; // &dense=1 : all on foot , packed within 150 units like the job at its busiest ; &dense=cars : all driving , within 250
  for(let i=0;i<n;i++){const a=i*2.4,r=jam?20+230*Math.sqrt(i/n):dense?12+138*Math.sqrt(i/n):18+i*7,o=ent(VIEW[0]+Math.cos(a)*r,VIEW[1]+Math.sin(a)*r,(i%8)|(jam||(i%3===2&&!dense)?0x80:0)|((i%6)<<4)|(i%4===1&&!jam?8:0));
    o.ang=a;o.born=-1e9;o.step=i;o.speed=i%2?80:0;others.set(100+i,o);names.set(100+i,"parolee"+(100+i));o.seen=1e12;}
  if(Q.get("bubble"))me.bubble=Q.get("bubble"),me.bubbleUntil=1e12;
  if(Q.get("jack")){const [dx,dy,a=0,m=4]=Q.get("jack").split(",").map(Number),o=ent(VIEW[0]+dx,VIEW[1]+dy,0x80|((m-1)&7)); // &jack=dx,dy[,angle,model] : a car parked that far off
    o.ang=a;o.born=-1e9;o.seen=1e12;o.spd=0;others.set(99,o);names.set(99,"Rosco");}
  if(Q.get("lockups"))buildLockups(Q.get("lockups").split(";").map(t=>t.split(",").map(Number)));
  if(Q.get("van")){const [x,y,hp=450,a=0]=Q.get("van").split(",").map(Number),open=Q.get("open"); // &van=x,y[,hp,angle] [&open=1] [&loading=1]
    van={st:open?VAN_CRACKED:VAN_OUT,no:1,from:[x,y],to:[x+3000,y],hpMax:450,hp:open?0:hp,loot:3300,due:2400,depart:Q.get("loading")?1200:-100,kind:districtAt(x,y),toKind:districtAt(x+3000,y)};
    vanEnt=ent(x,y,0x80);vanEnt.ang=vanEnt.heading=a;vanEnt.born=-1e9;vanEnt.seen=1e12;
    if(open)for(let i=0;i<10;i++){const b=i*0.63,r=12+(i*7)%26;onOrdnance(new DataView(Uint8Array.of(1,4,i+1,0,...new Uint8Array(new Float32Array([x+Math.cos(b)*r,y+Math.sin(b)*r]).buffer)).buffer),0);}
    for(const c of ordnance.values())c.until=1e12;}
  if(Q.get("shops"))buildShops(Q.get("shops").split(";").map(t=>t.split(",").map(Number)));
  if(Q.get("race")){const pts=Q.get("race").split(";").map(t=>t.split(",").map(Number)),nx=+(Q.get("next")||0); // &race=x,y;x,y;… &next=k ( 0 : taking entries )
    race={st:nx?RACE_ON:RACE_OPEN,no:1,start:nx?-400:900,end:1200,fee:50,purse:100,entrants:3,pts,res:[],kind:districtAt(pts[0][0],pts[0][1])};
    if(nx)racer={in:true,on:true,next:nx};else if(Q.get("entered"))racer={in:true};}
  for(let i=0;i<+(Q.get("cops")||0);i++){const a=1+i*2.1,r=30+i*14,o=ent(VIEW[0]+Math.cos(a)*r,VIEW[1]+Math.sin(a)*r,0x80);
    o.cop=true;o.ang=o.heading=a+1.6;o.copState=1|(i===0?COP_YOURS:0);o.born=-1e9;o.seen=1e12;cops.set(500+i,o);}
  if(Q.get("gun")){myWeapon=+Q.get("gun");owned=127;mags[myWeapon]=GUNS[myWeapon].mag;spares[myWeapon]=6;myHp=+(Q.get("hp")||64); // &gun=w [&hp=n] [&shop=1]
    let i=0;for(const id of others.keys())hpOf.set(id,[100,72,45,18][i++%4]);const o=others.get(101);if(o)tracer(me.x,me.y,o.x,o.y,5),tracers[0].life=tracers[0].max=1e9;
    onOrdnance(new DataView(Uint8Array.of(1,1,1,0,...new Uint8Array(new Float32Array([me.x+22,me.y-26]).buffer)).buffer),0);for(const c of ordnance.values())c.until=1e12;
    if(Q.get("shop"))toggleGuns(true);}
  last=performance.now();loop(last);
}else fetch("city.json").then(r=>r.json()).then(c=>{
  buildCity(c);jobKind=districtAt(hot.x,hot.y);
  const go=$("go");go.disabled=false;go.textContent="Walk out";
  if(Q.get("name"))join(Q.get("name"));
}).catch(e=>{$("go").textContent="the city would not load";throw e;});
updateHud();
requestAnimationFrame(loop);
