/*
 * Starfall's entry point. Configured by environment variables only ( the challenge's run.sh contract ) :
 *
 *   HOTSPOT_SEED   u64 seed of the starfall's path ( the core hotspot ) , default 1
 *   PORT           first UDP port , default 7000 ; the game listens on PORT .. PORT+PORTS-1
 *   PORTS          how many UDP ports , default 16
 *   BIND           address to bind , default 0.0.0.0
 *   WORKERS        fan-out threads , the tick thread included , default = online CPUs
 *   HTTP_PORT      AmmarServer's observatory , default PORT+1000 ; 0 turns it off
 */
#include "starfall.h"

#include <stdio.h>
#include <signal.h>
#include <unistd.h>

static unsigned long long env_u64(const char * name,unsigned long long def)
{
  const char * v = getenv(name);
  if ( (v==0) || (v[0]==0) ) { return def; }
  char * end = 0;
  unsigned long long r = strtoull(v,&end,10);
  if ( (end==v) || (*end!=0) ) { fprintf(stderr,"starfall: %s=%s is not a number , using %llu\n",name,v,def); return def; }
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
  const char * bind = getenv("BIND");
  if ( (bind==0) || (bind[0]==0) ) { bind = "0.0.0.0"; }

  if (!net_start(bind,port,ports)) { return 1; }
  fprintf(stderr,"starfall: udp %s:%u-%u , %u receive threads\n",bind,port,port+ports-1,ports);

  /* The observatory is a nice-to-have : the game runs whether or not its port can be bound. */
  if (httpPort!=0)
  {
    if (!http_start(httpPort)) { fprintf(stderr,"starfall: the observatory could not start on port %u , carrying on without it\n",httpPort); }
  }

  return game_run(seed,workers);
}
