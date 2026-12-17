/*
 * Big Heist's entry point. Configured by environment variables only ( the challenge's run.sh contract ) :
 *
 *   HOTSPOT_SEED   u64 seed of the job's path ( the core hotspot ) , default 1
 *   TERRAIN        the terrain map , default terrain.txt ( generated from Out on Parole by build.sh ) ;
 *                  TERRAIN=open runs the open map instead
 *   PORT           first UDP port , default 7000 ; the game listens on PORT .. PORT+PORTS-1
 *   PORTS          how many UDP ports , default 16
 *   BIND           address to bind , default 0.0.0.0
 *   WORKERS        fan-out threads , the tick thread included , default = online CPUs
 *   HTTP_PORT      AmmarServer : the browser client , its WebSocket ( /ws ) , the observatory and the JSON ,
 *                  default PORT+1000 ; 0 turns it off
 *   WEB_ROOT       the browser client's files AmmarServer serves , default web
 *   START_CASH     cash every new player starts with , default 0 ( for trying the cars )
 *   DEATH_DROP     a knocked out player drops 1/N of their cash , default 4 ( 1 = all , 0 = nothing )
 *   RACE_COUNTDOWN seconds from a street race's announcement to its start , default 60 ( 5 .. 600 )
 *   VAN_FIRST      seconds from the start to the first armoured van , default 100 ( 1 .. 3600 )
 *   VAN_LOAD       seconds an armoured van is loading , announced , before it pulls out , default 30 ( 0 .. 600 )
 */
#include "bigheist.h"

#include <stdio.h>
#include <signal.h>
#include <unistd.h>

static unsigned long long env_u64(const char * name,unsigned long long def)
{
  const char * v = getenv(name);
  if ( (v==0) || (v[0]==0) ) { return def; }
  char * end = 0;
  unsigned long long r = strtoull(v,&end,10);
  if ( (end==v) || (*end!=0) ) { fprintf(stderr,"bigheist: %s=%s is not a number , using %llu\n",name,v,def); return def; }
  return r;
}

int main(void)
{
  setvbuf(stderr,0,_IOLBF,0);
  signal(SIGPIPE,SIG_IGN);

  uint64_t seed = env_u64("HOTSPOT_SEED",1);
  unsigned int port  = (unsigned int) env_u64("PORT",7000);
  unsigned int ports = (unsigned int) env_u64("PORTS",NPORTS_DEFAULT);
  long cpus = sysconf(_SC_NPROCESSORS_ONLN);
  unsigned int workers = (unsigned int) env_u64("WORKERS",(cpus>0) ? (unsigned long long) cpus : 4);
  unsigned int httpPort = (unsigned int) env_u64("HTTP_PORT",port+1000);
  gameStartCash = (uint32_t) env_u64("START_CASH",0);   /* cash only : the core balance always starts at 0 */
  gameDeathDrop = (uint32_t) env_u64("DEATH_DROP",4);
  raceCountdownSecs = (uint32_t) env_u64("RACE_COUNTDOWN",60);
  if (raceCountdownSecs<5) { raceCountdownSecs = 5; }
  if (raceCountdownSecs>600) { raceCountdownSecs = 600; }
  vanFirstSecs = (uint32_t) env_u64("VAN_FIRST",100);
  if (vanFirstSecs<1) { vanFirstSecs = 1; }
  if (vanFirstSecs>3600) { vanFirstSecs = 3600; }
  vanLoadSecs = (uint32_t) env_u64("VAN_LOAD",30);
  if (vanLoadSecs>600) { vanLoadSecs = 600; }
  const char * webRoot = getenv("WEB_ROOT");
  if ( (webRoot==0) || (webRoot[0]==0) ) { webRoot = "web"; }
  const char * bind = getenv("BIND");
  if ( (bind==0) || (bind[0]==0) ) { bind = "0.0.0.0"; }

  /* The terrain map has to be the very one the bots load : no map , or a broken one , and the server refuses to
   * start rather than run a different world. */
  const char * terrain = getenv("TERRAIN");
  if ( (terrain==0) || (terrain[0]==0) ) { terrain = "terrain.txt"; }
  if (strcmp(terrain,"open")==0) { terrain_open(); fprintf(stderr,"bigheist: the open map ( no terrain )\n"); }
  else
  {
    int t = terrain_load(terrain);
    if (t==0) { fprintf(stderr,"bigheist: no terrain map at %s ( build.sh writes it ; TERRAIN=open runs without one )\n",terrain); return 1; }
    if (t<0) { return 1; }
    /* the streets ( roads.txt , beside the terrain map ) : where the police , the armoured van and the races drive */
    const char * roads = getenv("ROADS");
    if ( (roads==0) || (roads[0]==0) ) { roads = "roads.txt"; }
    if (terrain_load_roads(roads)<=0) { fprintf(stderr,"bigheist: no road map at %s , the police and the van take every cell a car may use\n",roads); }
    long open = 0 , road = 0;
    for (int i=0; i<GRID*GRID; i++) { open += (terrainCells[i]!=0); road += roadCells[i]; }
    fprintf(stderr,"bigheist: terrain %s , %.1f%% open , %.1f%% asphalt , free layers %X , hotspot layers %X\n",
            terrain,100.0*open/(GRID*GRID),100.0*road/(GRID*GRID),terrainFree,terrainHot);
  }

  rxThreads = (unsigned int) env_u64("RX_THREADS",2);
  if (!net_start(bind,port,ports)) { return 1; }
  fprintf(stderr,"bigheist: udp %s:%u-%u , %u receive threads\n",bind,port,port+ports-1,nrxThreads);

  /* Browsers : AmmarServer serves the page and upgrades GET /ws for ws.c , on the one port. It is a nice-to-have ,
   * the game runs ( over UDP , and through the challenge's bridge ) whether or not that port can be bound. */
  if (httpPort!=0)
  {
    int webSocket = ws_start();
    if (!webSocket) { fprintf(stderr,"bigheist: the WebSocket endpoint could not start , browsers cannot play directly\n"); }
    if (!http_start(httpPort,webRoot,webSocket)) { fprintf(stderr,"bigheist: AmmarServer could not start on port %u , carrying on without it\n",httpPort); }
    else if (webSocket) { fprintf(stderr,"bigheist: websocket ws://%s:%u/ws\n",bind,httpPort); }
  }

  return game_run(seed,workers);
}
