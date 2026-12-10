/*
 * The HTTP side of Out on Parole Online : AmmarServer ( https://github.com/AmmarkoV/AmmarServer ) in API mode.
 *
 * The game itself is UDP ( net.c ) and WebSocket ( ws.c ). AmmarServer , on HTTP_PORT , serves the game to
 * browsers and the world from the outside :
 *
 *   GET /              the browser client ( web/index.html , the 3D city ) and every other file under web/
 *   GET /ws            the game's WebSocket : AmmarServer answers the upgrade and hands the socket to ws.c
 *                      ( AmmServer_SetAPIWebSocketHandler ) , so the page plays on the port it came from
 *   GET /observatory   a live map of where everyone is , the job , the leaderboard
 *   GET /world.json    a 100 x 100 density map of the city , the job , the leaderboard
 *   GET /stats.json    the server's own numbers : tick time , fan-out time , late ticks , bandwidth
 *   GET /health        "ok"
 *
 * The files under web/ are listed at start , and again ( at most once a second ) when a request misses ; nothing
 * outside that list is ever opened , so no path can climb out of it. Each is read from disk on each request ,
 * so an edited page shows on the next reload. A file bigger than the response buffer , which is sized to the
 * biggest file at start , is answered 500. A file
 * with a .gz beside it ( build.sh compresses the big vendored ones ) goes out gzipped to browsers that take it.
 *
 * API mode answers every request from one event loop thread with one C callback , so the whole HTTP side
 * costs one thread that sleeps unless somebody is looking. The tick thread publishes a snapshot once a
 * second ( snapshot_publish ) ; a request copies it out under a mutex that the tick thread holds only for a
 * memcpy , so nobody watching can slow a tick down.
 */
#include "starfall.h"
#include "AmmServerlib.h"

#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>

static pthread_mutex_t snapLock = PTHREAD_MUTEX_INITIALIZER;
static struct world_snapshot published;

void snapshot_publish(const struct world_snapshot * s)
{
  pthread_mutex_lock(&snapLock);
  memcpy(&published,s,sizeof(published));
  pthread_mutex_unlock(&snapLock);
}

void snapshot_read(struct world_snapshot * s)
{
  pthread_mutex_lock(&snapLock);
  memcpy(s,&published,sizeof(published));
  pthread_mutex_unlock(&snapLock);
}

#define WriteLiteral(res,lit) AmmServer_APIResponseWrite((res),(lit),(unsigned int)(sizeof(lit)-1))

static void WriteDouble(struct AmmServer_APIResponse * res,double v)
{
  char tmp[64];
  int n = snprintf(tmp,sizeof(tmp),"%.3f",v);
  if (n>0) { AmmServer_APIResponseWrite(res,tmp,(unsigned int) n); }
}

static const char observatory[] =
"<!DOCTYPE html><html><head><meta charset=utf-8><title>Out on Parole Online : the observatory</title>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<style>body{margin:0;background:#070b1a;color:#cfd8ff;font:14px system-ui,sans-serif;display:flex;flex-wrap:wrap;gap:20px;padding:20px}"
"canvas{background:#0b1430;border:1px solid #243063;image-rendering:pixelated;width:min(90vw,640px);height:min(90vw,640px)}"
"h1{font-size:20px;margin:0 0 10px;color:#ffe9a8}table{border-collapse:collapse}td{padding:2px 10px 2px 0}"
".k{color:#8792c4}.v{font-variant-numeric:tabular-nums}</style></head><body>"
"<canvas id=c width=100 height=100></canvas><div><h1>Out on Parole Online : the observatory</h1>"
"<table id=s></table><h1 style='margin-top:20px'>Biggest takes</h1><table id=b></table>"
"<p class=k>served by AmmarServer , refreshed every second</p></div><script>"
"const c=document.getElementById('c'),g=c.getContext('2d'),img=g.createImageData(100,100);"
"const esc=t=>String(t).replace(/[&<>]/g,m=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[m]));"
"async function tick(){try{const w=await(await fetch('world.json')).json(),s=await(await fetch('stats.json')).json();"
"let mx=1;for(const d of w.density)mx=Math.max(mx,d);"
"for(let i=0;i<w.density.length;i++){const t=Math.sqrt(w.density[i]/mx),o=i*4;"
"img.data[o]=11+t*244;img.data[o+1]=20+t*200;img.data[o+2]=48+t*120;img.data[o+3]=255;}"
"g.putImageData(img,0,0);g.strokeStyle='#ffe9a8';g.lineWidth=0.6;g.beginPath();"
"g.arc(w.hotspot.x/100,w.hotspot.y/100,Math.max(2,w.hotspot.r/100),0,7);g.stroke();"
"document.getElementById('s').innerHTML=[['tick',s.tick],['parolees online',s.online],['driving',s.driving],['avg tick (ms)',s.avg_tick_ms],"
"['worst tick (ms)',s.worst_tick_ms],['avg fan-out (ms)',s.avg_fanout_ms],['late ticks',s.late_ticks],"
"['out (MB/s)',s.mb_out_per_sec],['bytes/player/s',Math.round(s.bytes_per_player_per_sec)],['hustles',s.uses],"
"['briefcases',s.legendaries],['bags of cash',s.mythics],['busted',s.busts],['cars sold',s.cars],['runs delivered',s.runs],['police chases',s.chases],['picked up by the police',s.cop_busts],['police cars out',s.cops],['resprays',s.sprays],['tip-offs',s.tips],['bounties paid',s.bounties],['street races run',s.races],['race entries',s.racers],['guns sold',s.guns],['shots fired',s.shots],['knockouts',s.knockouts],['ammo crates taken',s.crates_taken],['armoured vans out',s.vans],['vans cracked',s.vans_cracked],['cash put in lockups',s.stashed],['cars jacked',s.jacks]].map(r=>'<tr><td class=k>'+r[0]+'</td><td class=v>'+r[1]+'</td></tr>').join('');"
"document.getElementById('b').innerHTML=w.board.map((p,i)=>'<tr><td class=k>'+(i+1)+'</td><td>'+esc(p.name)+'</td><td class=v>'+p.balance+'</td></tr>').join('');"
"}catch(e){}setTimeout(tick,1000)}tick();</script></body></html>";

static void AnswerWorld(struct AmmServer_APIResponse * res)
{
  static struct world_snapshot s;           /* only ever used from AmmarServer's one event loop thread */
  snapshot_read(&s);
  AmmServer_APIResponseReset(res,200,"application/json");
  WriteLiteral(res,"{\"tick\":");      AmmServer_APIResponseWriteInteger(res,s.tick);
  WriteLiteral(res,",\"online\":");    AmmServer_APIResponseWriteInteger(res,s.online);
  WriteLiteral(res,",\"hotspot\":{\"x\":"); WriteDouble(res,s.hotspotX);
  WriteLiteral(res,",\"y\":");         WriteDouble(res,s.hotspotY);
  WriteLiteral(res,",\"r\":");         WriteDouble(res,s.hotspotR);
  WriteLiteral(res,"},\"grid\":");     AmmServer_APIResponseWriteInteger(res,DENSITY_GRID);
  WriteLiteral(res,",\"cell\":");      AmmServer_APIResponseWriteInteger(res,(long long) (WORLD_SIZE/DENSITY_GRID));
  WriteLiteral(res,",\"board\":[");
  for (uint32_t i=0; i<s.boardCount; i++)
  {
    if (i) { WriteLiteral(res,","); }
    WriteLiteral(res,"{\"id\":");      AmmServer_APIResponseWriteInteger(res,s.board[i].id);
    WriteLiteral(res,",\"name\":\"");  AmmServer_APIResponseWriteJSONString(res,s.board[i].name,(unsigned int) strlen(s.board[i].name));
    WriteLiteral(res,"\",\"balance\":"); AmmServer_APIResponseWriteInteger(res,(long long) s.board[i].balance);
    WriteLiteral(res,"}");
  }
  WriteLiteral(res,"],\"density\":[");
  for (uint32_t i=0; i<DENSITY_GRID*DENSITY_GRID; i++)
  {
    if (i) { WriteLiteral(res,","); }
    AmmServer_APIResponseWriteInteger(res,s.density[i]);
  }
  WriteLiteral(res,"]}");
}

static void AnswerStats(struct AmmServer_APIResponse * res)
{
  static struct world_snapshot s;
  snapshot_read(&s);
  AmmServer_APIResponseReset(res,200,"application/json");
  WriteLiteral(res,"{\"tick\":");                   AmmServer_APIResponseWriteInteger(res,s.tick);
  WriteLiteral(res,",\"online\":");                 AmmServer_APIResponseWriteInteger(res,s.online);
  WriteLiteral(res,",\"avg_tick_ms\":");            WriteDouble(res,s.avgTickMs);
  WriteLiteral(res,",\"worst_tick_ms\":");          WriteDouble(res,s.worstTickMs);
  WriteLiteral(res,",\"avg_fanout_ms\":");          WriteDouble(res,s.avgFanoutMs);
  WriteLiteral(res,",\"late_ticks\":");             AmmServer_APIResponseWriteInteger(res,s.lateTicks);
  WriteLiteral(res,",\"mb_out_per_sec\":");         WriteDouble(res,s.mbOutPerSec);
  WriteLiteral(res,",\"bytes_per_player_per_sec\":"); WriteDouble(res,s.bytesPerPlayerPerSec);
  WriteLiteral(res,",\"uses\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.uses);
  WriteLiteral(res,",\"legendaries\":");            AmmServer_APIResponseWriteInteger(res,(long long) s.legendaries);
  WriteLiteral(res,",\"mythics\":");                AmmServer_APIResponseWriteInteger(res,(long long) s.mythics);
  WriteLiteral(res,",\"busts\":");                  AmmServer_APIResponseWriteInteger(res,(long long) s.busts);
  WriteLiteral(res,",\"cars\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.cars);
  WriteLiteral(res,",\"runs\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.runs);
  WriteLiteral(res,",\"driving\":");                AmmServer_APIResponseWriteInteger(res,(long long) s.driving);
  WriteLiteral(res,",\"cops\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.cops);
  WriteLiteral(res,",\"chases\":");                 AmmServer_APIResponseWriteInteger(res,(long long) s.chases);
  WriteLiteral(res,",\"cop_busts\":");              AmmServer_APIResponseWriteInteger(res,(long long) s.copBusts);
  WriteLiteral(res,",\"sprays\":");                 AmmServer_APIResponseWriteInteger(res,(long long) s.sprays);
  WriteLiteral(res,",\"tips\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.tips);
  WriteLiteral(res,",\"bounties\":");               AmmServer_APIResponseWriteInteger(res,(long long) s.bounties);
  WriteLiteral(res,",\"races\":");                  AmmServer_APIResponseWriteInteger(res,(long long) s.races);
  WriteLiteral(res,",\"racers\":");                 AmmServer_APIResponseWriteInteger(res,(long long) s.racers);
  WriteLiteral(res,",\"guns\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.guns);
  WriteLiteral(res,",\"shots\":");                  AmmServer_APIResponseWriteInteger(res,(long long) s.shots);
  WriteLiteral(res,",\"knockouts\":");              AmmServer_APIResponseWriteInteger(res,(long long) s.knockouts);
  WriteLiteral(res,",\"crates_taken\":");           AmmServer_APIResponseWriteInteger(res,(long long) s.cratesTaken);
  WriteLiteral(res,",\"vans\":");                   AmmServer_APIResponseWriteInteger(res,(long long) s.vans);
  WriteLiteral(res,",\"vans_cracked\":");           AmmServer_APIResponseWriteInteger(res,(long long) s.vansCracked);
  WriteLiteral(res,",\"stashed\":");                AmmServer_APIResponseWriteInteger(res,(long long) s.stashed);
  WriteLiteral(res,",\"jacks\":");                  AmmServer_APIResponseWriteInteger(res,(long long) s.jacks);
  WriteLiteral(res,",\"datagrams_out\":");          AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.datagramsOut));
  WriteLiteral(res,",\"datagrams_in\":");           AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.datagramsIn));
  WriteLiteral(res,",\"tx_drops\":");               AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.txDrops));
  WriteLiteral(res,",\"slow_kicks\":");             AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.slowKicks));
  WriteLiteral(res,",\"connections_accepted\":");   AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.accepted));
  WriteLiteral(res,",\"connections_closed\":");     AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.closed));
  WriteLiteral(res,"}");
}

/* ------------------------------------------------------------------ the browser client's files ( web/ ) */
#define WEB_MAX_FILES 256
struct webfile
{
  char url[128];                        /* "/index.html" */
  char path[512];                       /* on disk */
  const char * type;
  int gz;                               /* a .gz of it sits beside it */
  int cache;                            /* vendored or binary : let the browser keep it a day */
};
static struct webfile webFiles[WEB_MAX_FILES];
static unsigned int webCount = 0;
static unsigned long webLargest = 0;
static char webRootPath[512] = "";
static int64_t lastScan = 0;

static const char * mime_of(const char * name,int * cache)
{
  const char * dot = strrchr(name,'.');
  *cache = 0;
  if (dot==0) { return "application/octet-stream"; }
  if (strcmp(dot,".html")==0) { return "text/html; charset=utf-8"; }
  if ( (strcmp(dot,".js")==0) || (strcmp(dot,".mjs")==0) ) { return "text/javascript; charset=utf-8"; }
  if (strcmp(dot,".json")==0) { return "application/json"; }
  if (strcmp(dot,".css")==0)  { return "text/css; charset=utf-8"; }
  if (strcmp(dot,".txt")==0)  { return "text/plain; charset=utf-8"; }
  *cache = 1;
  if (strcmp(dot,".ogg")==0)  { return "audio/ogg"; }
  if (strcmp(dot,".png")==0)  { return "image/png"; }
  if (strcmp(dot,".svg")==0)  { return "image/svg+xml"; }
  if (strcmp(dot,".ico")==0)  { return "image/x-icon"; }
  return "application/octet-stream";
}

static void scan_web(const char * dir,const char * url,int depth)
{
  DIR * d = opendir(dir);
  if (d==0) { return; }
  struct dirent * e;
  while ( (e=readdir(d))!=0 )
  {
    if (e->d_name[0]=='.') { continue; }            /* ., .., and hidden files */
    char path[512],u[128];
    if ( (snprintf(path,sizeof(path),"%s/%s",dir,e->d_name)>=(int) sizeof(path)) ||
         (snprintf(u,sizeof(u),"%s/%s",url,e->d_name)>=(int) sizeof(u)) ) { continue; }
    struct stat st;
    if (stat(path,&st)!=0) { continue; }
    if (S_ISDIR(st.st_mode)) { if (depth<4) { scan_web(path,u,depth+1); } continue; }
    if (!S_ISREG(st.st_mode)) { continue; }
    size_t n = strlen(e->d_name);
    if ( (n>3) && (strcmp(e->d_name+n-3,".gz")==0) ) { continue; }     /* found through the file it compresses */
    if (webCount==WEB_MAX_FILES) { fprintf(stderr,"starfall: more than %d files under web/ , serving the first ones\n",WEB_MAX_FILES); break; }
    struct webfile * f = &webFiles[webCount++];
    snprintf(f->url,sizeof(f->url),"%s",u);
    snprintf(f->path,sizeof(f->path),"%s",path);
    f->type = mime_of(e->d_name,&f->cache);
    if (strstr(u,"/vendor/")!=0) { f->cache = 1; }
    if ((unsigned long) st.st_size>webLargest) { webLargest = (unsigned long) st.st_size; }
    char gz[520];
    struct stat gst;
    snprintf(gz,sizeof(gz),"%s.gz",path);
    f->gz = (stat(gz,&gst)==0) && S_ISREG(gst.st_mode);
  }
  closedir(d);
}

static const struct webfile * find_web(const char * url,unsigned int n)
{
  for (unsigned int i=0; i<webCount; i++)
  {
    if ( (strlen(webFiles[i].url)==n) && (memcmp(webFiles[i].url,url,n)==0) ) { return &webFiles[i]; }
  }
  return 0;
}

/* Read a file straight into the response. 0 when it is gone or too big for the buffer. */
static int answer_file(struct AmmServer_APIRequest * rqst,struct AmmServer_APIResponse * res,const struct webfile * f)
{
  unsigned int ael = 0;
  const char * ae = AmmServer_APIRequestHeader(rqst,"Accept-Encoding",&ael);
  int gz = f->gz && ae && (memmem(ae,ael,"gzip",4)!=0);
  char path[520];
  snprintf(path,sizeof(path),gz ? "%s.gz" : "%s",f->path);
  FILE * fp = fopen(path,"rb");
  if (fp==0) { return 0; }
  AmmServer_APIResponseReset(res,200,f->type);
  size_t got = fread(res->body,1,res->maxBodyLength,fp);
  int whole = feof(fp) || (fgetc(fp)==EOF);
  fclose(fp);
  if (!whole) { return 0; }
  res->bodyLength = (unsigned int) got;
  if (gz) { res->extraHeaders = f->cache ? "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\nCache-Control: max-age=86400\r\n"
                                         : "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\nCache-Control: no-cache\r\n"; }
  else    { res->extraHeaders = f->cache ? "Cache-Control: max-age=86400\r\n" : "Cache-Control: no-cache\r\n"; }
  return 1;
}

static void HandleRequest(struct AmmServer_APIRequest * rqst,struct AmmServer_APIResponse * res)
{
  /* the observatory is meant to be looked at from anywhere , including a page served by the bridge */
  res->extraHeaders = "Access-Control-Allow-Origin: *\r\nCache-Control: no-cache\r\n";

  const char * url = rqst->path;
  unsigned int urlLen = (unsigned int) rqst->pathLength;
  if ( (urlLen==1) && (url[0]=='/') ) { url = "/index.html"; urlLen = 11; }
  const struct webfile * wf = find_web(url,urlLen);
  if ( (wf==0) && webRootPath[0] && (now_ns()-lastScan>1000000000LL) )
  {
    /* a file added since : list the folder again , at most once a second */
    lastScan = now_ns();
    webCount = 0;
    scan_web(webRootPath,"",0);
    wf = find_web(url,urlLen);
  }

  if (wf!=0)
  {
    if (!answer_file(rqst,res,wf))
    {
      AmmServer_APIResponseReset(res,500,"application/json");
      res->extraHeaders = 0;
      WriteLiteral(res,"{\"error\":\"could not read the file\"}");
    }
  }
  else if (AmmServer_APIRequestMatch(rqst,"/ws"))
  {
    /* only a proper upgrade is handed over ; a plain GET lands here */
    AmmServer_APIResponseReset(res,426,"text/plain; charset=utf-8");
    res->extraHeaders = "Upgrade: websocket\r\n";
    WriteLiteral(res,"This is Out on Parole Online's game socket : connect with a WebSocket ( ws://this-host/ws ).\n");
  }
  else if ( AmmServer_APIRequestMatch(rqst,"/observatory") || AmmServer_APIRequestMatch(rqst,"/") || AmmServer_APIRequestMatch(rqst,"/index.html") )
  {
    AmmServer_APIResponseReset(res,200,"text/html; charset=utf-8");
    res->extraHeaders = "Cache-Control: no-cache\r\n";
    WriteLiteral(res,observatory);
  }
  else if (AmmServer_APIRequestMatch(rqst,"/world.json")) { AnswerWorld(res); }
  else if (AmmServer_APIRequestMatch(rqst,"/stats.json")) { AnswerStats(res); }
  else if (AmmServer_APIRequestMatch(rqst,"/health"))
  {
    AmmServer_APIResponseReset(res,200,"text/plain");
    WriteLiteral(res,"ok");
  }
  else
  {
    AmmServer_APIResponseReset(res,404,"application/json");
    WriteLiteral(res,"{\"error\":\"not found\"}");
  }

  if (AmmServer_APIResponseOverflowed(res))
  {
    AmmServer_APIResponseReset(res,500,"application/json");
    WriteLiteral(res,"{\"error\":\"response too large\"}");
  }
}

/* On AmmarServer's event loop : a GET /ws it has just answered 101 on. ws.c takes the socket from here. */
static void HandleWebSocket(struct AmmServer_Instance * instance,const struct AmmServer_APIRequest * rqst,int fd,
                            const char * leftover,unsigned int leftoverLength,void * userData)
{
  (void) instance; (void) rqst; (void) userData;
  ws_adopt(fd,leftover,leftoverLength);
}

int http_start(unsigned int port,const char * webRoot,int webSocket)
{
  if (webRoot!=0) { snprintf(webRootPath,sizeof(webRootPath),"%s",webRoot); scan_web(webRoot,"",0); lastScan = now_ns(); }
  /* the density map is the biggest JSON answer ( 10,000 numbers of up to 5 digits and their commas ) ; the
   * response buffer is one per server , so it can as well hold the biggest file whole */
  unsigned long size = 128*1024;
  if (webLargest+1024>size) { size = webLargest+1024; }
  struct AmmServer_Instance * instance = AmmServer_StartAPI("starfall-http","0.0.0.0",port,"/dev/null",(void *) &HandleRequest,(unsigned int) size);
  if (instance==0) { return 0; }
  if ( webSocket && !AmmServer_SetAPIWebSocketHandler(instance,"/ws",&HandleWebSocket,0) )
  { fprintf(stderr,"starfall: AmmarServer would not take the WebSocket handler , browsers cannot play on port %u\n",port); }
  if (webCount>0) { fprintf(stderr,"starfall: AmmarServer %s serving the game ( %u files from %s ) on http://0.0.0.0:%u/ , the observatory on /observatory\n",AmmServer_Version(),webCount,webRoot,port); }
  else            { fprintf(stderr,"starfall: AmmarServer %s serving the observatory on http://0.0.0.0:%u/ ( no client files at %s )\n",AmmServer_Version(),port,webRoot ? webRoot : "-"); }
  return 1;
}
