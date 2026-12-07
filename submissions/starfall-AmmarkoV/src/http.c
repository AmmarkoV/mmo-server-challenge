/*
 * The HTTP side of Starfall : AmmarServer ( https://github.com/AmmarkoV/AmmarServer ) in API mode.
 *
 * The game itself is UDP ( net.c ) ; browsers reach it through the challenge's WebSocket bridge. What
 * AmmarServer serves , on HTTP_PORT , is the world from the outside :
 *
 *   GET /              the observatory : a live map of where everyone is , the starfall , the leaderboard
 *   GET /world.json    a 100 x 100 density map of the meadow , the starfall , the leaderboard
 *   GET /stats.json    the server's own numbers : tick time , fan-out time , late ticks , bandwidth
 *   GET /health        "ok"
 *
 * API mode answers every request from one event loop thread with one C callback , so the whole HTTP side
 * costs one thread that sleeps unless somebody is looking. The tick thread publishes a snapshot once a
 * second ( snapshot_publish ) ; a request copies it out under a mutex that the tick thread holds only for a
 * memcpy , so nobody watching can slow a tick down.
 */
#include "starfall.h"
#include "AmmServerlib.h"

#include <stdio.h>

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
"<!DOCTYPE html><html><head><meta charset=utf-8><title>Starfall observatory</title>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<style>body{margin:0;background:#070b1a;color:#cfd8ff;font:14px system-ui,sans-serif;display:flex;flex-wrap:wrap;gap:20px;padding:20px}"
"canvas{background:#0b1430;border:1px solid #243063;image-rendering:pixelated;width:min(90vw,640px);height:min(90vw,640px)}"
"h1{font-size:20px;margin:0 0 10px;color:#ffe9a8}table{border-collapse:collapse}td{padding:2px 10px 2px 0}"
".k{color:#8792c4}.v{font-variant-numeric:tabular-nums}</style></head><body>"
"<canvas id=c width=100 height=100></canvas><div><h1>&#10022; Starfall observatory</h1>"
"<table id=s></table><h1 style='margin-top:20px'>Brightest collections</h1><table id=b></table>"
"<p class=k>served by AmmarServer , refreshed every second</p></div><script>"
"const c=document.getElementById('c'),g=c.getContext('2d'),img=g.createImageData(100,100);"
"const esc=t=>String(t).replace(/[&<>]/g,m=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[m]));"
"async function tick(){try{const w=await(await fetch('world.json')).json(),s=await(await fetch('stats.json')).json();"
"let mx=1;for(const d of w.density)mx=Math.max(mx,d);"
"for(let i=0;i<w.density.length;i++){const t=Math.sqrt(w.density[i]/mx),o=i*4;"
"img.data[o]=11+t*244;img.data[o+1]=20+t*200;img.data[o+2]=48+t*120;img.data[o+3]=255;}"
"g.putImageData(img,0,0);g.strokeStyle='#ffe9a8';g.lineWidth=0.6;g.beginPath();"
"g.arc(w.hotspot.x/100,w.hotspot.y/100,Math.max(2,w.hotspot.r/100),0,7);g.stroke();"
"document.getElementById('s').innerHTML=[['tick',s.tick],['wanderers online',s.online],['avg tick (ms)',s.avg_tick_ms],"
"['worst tick (ms)',s.worst_tick_ms],['avg fan-out (ms)',s.avg_fanout_ms],['late ticks',s.late_ticks],"
"['out (MB/s)',s.mb_out_per_sec],['bytes/player/s',Math.round(s.bytes_per_player_per_sec)],['forages',s.uses],"
"['comet pearls',s.legendaries],['fallen stars',s.mythics]].map(r=>'<tr><td class=k>'+r[0]+'</td><td class=v>'+r[1]+'</td></tr>').join('');"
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
  WriteLiteral(res,",\"datagrams_out\":");          AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.datagramsOut));
  WriteLiteral(res,",\"datagrams_in\":");           AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.datagramsIn));
  WriteLiteral(res,",\"tx_drops\":");               AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.txDrops));
  WriteLiteral(res,",\"slow_kicks\":");             AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.slowKicks));
  WriteLiteral(res,",\"connections_accepted\":");   AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.accepted));
  WriteLiteral(res,",\"connections_closed\":");     AmmServer_APIResponseWriteInteger(res,(long long) atomic_load(&netStats.closed));
  WriteLiteral(res,"}");
}

static void HandleRequest(struct AmmServer_APIRequest * rqst,struct AmmServer_APIResponse * res)
{
  /* the observatory is meant to be looked at from anywhere , including a page served by the bridge */
  res->extraHeaders = "Access-Control-Allow-Origin: *\r\nCache-Control: no-cache\r\n";

  if ( AmmServer_APIRequestMatch(rqst,"/") || AmmServer_APIRequestMatch(rqst,"/index.html") )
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

int http_start(unsigned int port)
{
  /* the density map is the biggest answer : 10,000 numbers of up to 5 digits and their commas */
  struct AmmServer_Instance * instance = AmmServer_StartAPI("starfall-http","0.0.0.0",port,"/dev/null",(void *) &HandleRequest,128*1024);
  if (instance==0) { return 0; }
  fprintf(stderr,"starfall: AmmarServer %s serving the observatory on http://0.0.0.0:%u/\n",AmmServer_Version(),port);
  return 1;
}
