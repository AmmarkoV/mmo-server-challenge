/*
 * The UDP transport ( docs/PROTOCOL.md -> UDP transport ).
 *
 * Receive side : one thread per port. It owns that port's sessions from handshake to close : the stateless
 * cookie handshake , acks , reliable reordering , parsing every client frame into a compact event , rate
 * limits and idle timeouts. Events go to the tick thread through a per-thread inbox ( one mutex , swapped
 * once per tick ).
 *
 * Send side : the fan-out workers ( game.c ). The worker that built a client's view also packs it here :
 * reliable messages first , then the STATE and TICK_END frames , in DGRAM_MAX-byte segments of one buffer
 * that the kernel splits into datagrams itself ( UDP GSO ) , with sendmmsg batching TX_BATCH clients of a
 * port per system call.
 *
 * Nothing here takes a lock on the way from a client's datagram to its answer except the inbox : the two
 * sides of a session tell each other what they need through three atomics ( see struct session ).
 */
#include "starfall.h"

#include <stdio.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/udp.h>
#include <arpa/inet.h>

#ifndef UDP_SEGMENT
 #define UDP_SEGMENT 103
#endif
#ifndef SOL_UDP
 #define SOL_UDP 17
#endif

struct net_stats netStats;
_Atomic uint32_t currentTick;

static int socks[MAX_PORTS];
unsigned int rxThreads = 2;             /* receive threads ( RX_THREADS ) , set before net_start */
unsigned int nrxThreads = 0;            /* how many net_start started */
static unsigned int nports = 0;
static uint64_t cookieKey[2];
static int64_t netStart = 0;

int64_t now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return (int64_t) ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* the CPU time the calling thread has used ( a system call , unlike now_ns : for once per batch , not per record ) */
int64_t thread_cpu_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID,&ts);
  return (int64_t) ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

void buf_grow(struct buf * b,uint32_t need)
{
  uint32_t cap = (b->cap<256) ? 256 : b->cap;
  while (cap<need) { cap*=2; }
  uint8_t * p = (uint8_t *) realloc(b->p,cap);
  if (p==0) { fprintf(stderr,"starfall: out of memory growing a buffer to %u bytes\n",cap); abort(); }
  b->p = p;
  b->cap = cap;
}

unsigned int net_ports(void) { return nports; }

/* ------------------------------------------------------------------ SipHash-2-4 , for the cookies */
#define ROTL(x,b) (uint64_t)(((x)<<(b))|((x)>>(64-(b))))
#define SIPROUND do { v0+=v1; v1=ROTL(v1,13); v1^=v0; v0=ROTL(v0,32); \
                      v2+=v3; v3=ROTL(v3,16); v3^=v2;                  \
                      v0+=v3; v3=ROTL(v3,21); v3^=v0;                  \
                      v2+=v1; v1=ROTL(v1,17); v1^=v2; v2=ROTL(v2,32); } while (0)

static uint64_t siphash3(uint64_t a,uint64_t b,uint64_t c)
{
  uint64_t v0 = cookieKey[0] ^ 0x736f6d6570736575ULL;
  uint64_t v1 = cookieKey[1] ^ 0x646f72616e646f6dULL;
  uint64_t v2 = cookieKey[0] ^ 0x6c7967656e657261ULL;
  uint64_t v3 = cookieKey[1] ^ 0x7465646279746573ULL;
  uint64_t m[3] = { a , b , c };
  for (int i=0; i<3; i++) { v3^=m[i]; SIPROUND; SIPROUND; v0^=m[i]; }
  uint64_t last = (uint64_t) 24 << 56;
  v3^=last; SIPROUND; SIPROUND; v0^=last;
  v2^=0xff; SIPROUND; SIPROUND; SIPROUND; SIPROUND;
  return v0^v1^v2^v3;
}

static uint64_t addr_key(const struct sockaddr_in * a)
{
  return ((uint64_t) a->sin_addr.s_addr << 16) | (uint64_t) a->sin_port;
}

/* Cookies are good for the 10 s window they were made in and the one after it. */
static uint64_t cookie_epoch(void) { return (uint64_t) ((now_ns()-netStart) / 10000000000LL); }
static uint64_t make_cookie(uint64_t key,uint64_t nonce,uint64_t epoch) { return siphash3(key,nonce,epoch); }

/* ------------------------------------------------------------------ receive side */
struct rx
{
  unsigned int idx;
  int fd;

  struct session ** table;              /* address -> session , chained */
  uint32_t tableBits;
  struct session ** list;               /* every session , for the sweep */
  uint32_t listCount,listCap;

  struct event * local;                 /* events from this pass , not yet handed over */
  uint32_t localCount,localCap;

  pthread_mutex_t lock;                 /* guards inbox */
  struct event * inbox;
  uint32_t inboxCount,inboxCap;
};

/* one per UDP port , then the inboxes of other transports ( net_rx_extra ) */
#define MAX_EXTRA_RX 4
static struct rx rxs[MAX_PORTS+MAX_EXTRA_RX];
static _Atomic unsigned int nextra = 0;

static struct event * push_event(struct rx * r,uint8_t type,struct session * s)
{
  if (r->localCount==r->localCap)
  {
    r->localCap = (r->localCap==0) ? 1024 : r->localCap*2;
    r->local = (struct event *) realloc(r->local,sizeof(struct event)*r->localCap);
    if (r->local==0) { fprintf(stderr,"starfall: out of memory for events\n"); abort(); }
  }
  struct event * e = &r->local[r->localCount++];
  e->type = type;
  e->s = s;
  return e;
}

static uint32_t table_slot(const struct rx * r,uint64_t key)
{
  return (uint32_t) ((key * 0x9E3779B97F4A7C15ULL) >> (64 - r->tableBits));
}

static struct session * find_session(struct rx * r,uint64_t key)
{
  struct session * s = r->table[table_slot(r,key)];
  while ( (s!=0) && (s->addrKey!=key) ) { s=s->hashNext; }
  return s;
}

static void reply(struct rx * r,const struct sockaddr_in * to,const uint8_t * d,unsigned int n)
{
  sendto(r->fd,d,n,MSG_DONTWAIT,(const struct sockaddr *) to,sizeof(*to));
}

/* Forget a session and tell the tick thread , which frees it. Nothing on this thread touches it after. */
static void close_session(struct rx * r,struct session * s,int sayBye)
{
  struct session ** pp = &r->table[table_slot(r,s->addrKey)];
  while (*pp!=s) { pp=&(*pp)->hashNext; }
  *pp = s->hashNext;

  struct session * moved = r->list[--r->listCount];
  r->list[s->listIndex] = moved;
  moved->listIndex = s->listIndex;

  if (sayBye)
  {
    uint8_t d[5];
    d[0]=K_BYE;
    wr_u32(d+1,s->id);
    reply(r,&s->addr,d,5);
  }
  for (uint32_t i=0; i<s->ooCount; i++) { free(s->oo[i].body); }
  s->ooCount = 0;
  atomic_store_explicit(&s->kill,1,memory_order_relaxed);
  push_event(r,EV_CLOSE,s);
  atomic_fetch_add_explicit(&netStats.closed,1,memory_order_relaxed);
}

/* Parse one reliable message's frames into events. 0 = a malformed core frame , which drops the client. */
static int deliver(struct rx * r,struct session * s,const uint8_t * body,uint32_t len)
{
  uint32_t p = 0;
  while (p<len)
  {
    if (len-p<2) { return 0; }
    uint32_t flen = rd_u16(body+p);
    if ( (flen==0) || (p+2+flen>len) ) { return 0; }
    uint8_t op = body[p+2];
    const uint8_t * pl = body+p+3;
    uint32_t plen = flen-1;
    s->rateMsgs++;

    switch (op)
    {
      case C_HELLO :
      {
        if ( (plen<1) || (plen!=1u+pl[0]) ) { return 0; }
        struct event * e = push_event(r,EV_HELLO,s);
        uint32_t n = pl[0];
        e->u8 = (uint8_t) n;
        if (n>sizeof(e->text)-1) { n=sizeof(e->text)-1; }
        memcpy(e->text,pl+1,n);
        e->text[n]=0;
        break;
      }
      case C_MOVE :
      {
        if (plen!=12) { return 0; }
        struct event * e = push_event(r,EV_MOVE,s);
        e->seq = rd_u32(pl);
        e->dx  = rd_f32(pl+4);
        e->dy  = rd_f32(pl+8);
        break;
      }
      case C_USE :
      {
        if (plen!=4) { return 0; }
        struct event * e = push_event(r,EV_USE,s);
        e->seq = rd_u32(pl);
        break;
      }
      case C_LAYER :
      {
        if (plen!=5) { return 0; }
        struct event * e = push_event(r,EV_LAYER,s);
        e->seq = rd_u32(pl);
        e->u8  = pl[4];
        break;
      }
      case C_CHAT :
      {
        /* A malformed extension frame is the game's business , not the core's : it is ignored , not fatal. */
        if ( (plen>=2) && (plen==1u+pl[0]) && (pl[0]<=120) )
        {
          struct event * e = push_event(r,EV_CHAT,s);
          e->u8 = pl[0];
          memcpy(e->text,pl+1,pl[0]);
          e->text[pl[0]]=0;
        }
        break;
      }
      case C_BUY :
      {
        if (plen==1)
        {
          struct event * e = push_event(r,EV_BUY,s);
          e->u8 = pl[0];
        }
        break;
      }
      case C_HORN : if (plen==0) { push_event(r,EV_HORN,s); } break;
      case C_RUN :
      {
        if (plen==1)
        {
          struct event * e = push_event(r,EV_RUN,s);
          e->u8 = pl[0];
        }
        break;
      }
      case C_STASH :
      {
        if (plen==1)
        {
          struct event * e = push_event(r,EV_STASH,s);
          e->u8 = pl[0];
        }
        break;
      }
      case C_JACK :
      {
        if (plen==4)
        {
          struct event * e = push_event(r,EV_JACK,s);
          e->seq = rd_u32(pl);
        }
        break;
      }
      case C_RACE :
      {
        if (plen==1)
        {
          struct event * e = push_event(r,EV_RACE,s);
          e->u8 = pl[0];
        }
        break;
      }
      case C_SHOOT :
      {
        if (plen==9)
        {
          struct event * e = push_event(r,EV_SHOOT,s);
          e->u8  = pl[0];
          e->dx  = rd_f32(pl+1);
          e->seq = rd_u32(pl+5);
        }
        break;
      }
      case C_WEAPON :
      case C_ARMS :
      {
        if (plen==1)
        {
          struct event * e = push_event(r,(op==C_ARMS) ? EV_ARMS : EV_WEAPON,s);
          e->u8 = pl[0];
        }
        break;
      }
      case C_RELOAD : if (plen==0) { push_event(r,EV_RELOAD,s); } break;
      case C_TIP :
      {
        if (plen==4)
        {
          struct event * e = push_event(r,EV_TIP,s);
          e->seq = rd_u32(pl);
        }
        break;
      }
      default :
        if (op<EXT_FIRST) { return 0; }   /* unknown core opcode */
        break;                            /* an extension this server does not know : ignored */
    }
    p += 2+flen;
  }
  return 1;
}

static void on_data(struct rx * r,const uint8_t * d,uint32_t n,const struct sockaddr_in * from)
{
  if (n<DATA_HDR) { return; }
  struct session * s = find_session(r,addr_key(from));
  if ( (s==0) || (rd_u32(d+1)!=s->id) ) { return; }
  if (atomic_load_explicit(&s->kill,memory_order_relaxed)) { return; }

  /* The whole datagram has to hold together before any of it counts. */
  uint32_t nrel = rd_u16(d+19);
  uint32_t p = DATA_HDR;
  for (uint32_t i=0; i<nrel; i++)
  {
    if (n<p+REL_HDR) { return; }
    uint32_t len = rd_u16(d+p+4);
    p += REL_HDR;
    if (n<p+len) { return; }
    p += len;
  }

  s->lastRx = now_ns();
  uint32_t tick = atomic_load_explicit(&currentTick,memory_order_relaxed);
  if (s->rateTick!=tick) { s->rateTick=tick; s->rateMsgs=0; s->rateBytes=0; }
  s->rateBytes += n;

  /* everything below ack has reached the client : the fan-out lets go of it on its next pass */
  uint32_t ack = rd_u32(d+5);
  uint32_t had = atomic_load_explicit(&s->peerAck,memory_order_relaxed);
  if ((int32_t)(ack-had)>0) { atomic_store_explicit(&s->peerAck,ack,memory_order_release); }

  int ok = 1;
  p = DATA_HDR;
  for (uint32_t i=0; (i<nrel) && ok; i++)
  {
    uint32_t seq = rd_u32(d+p);
    uint32_t len = rd_u16(d+p+4);
    const uint8_t * body = d+p+REL_HDR;
    p += REL_HDR+len;

    if ((int32_t)(seq-s->recvNext)<0) { continue; }            /* a resend we already have */
    if (seq!=s->recvNext)
    {
      /* early : hold it until the gap fills */
      uint32_t k;
      for (k=0; k<s->ooCount; k++) { if (s->oo[k].seq==seq) { break; } }
      if ( (k==s->ooCount) && (s->ooCount<OOO_MAX) )
      {
        uint8_t * copy = (uint8_t *) malloc(len ? len : 1);
        if (copy==0) { continue; }
        memcpy(copy,body,len);
        s->oo[s->ooCount].seq = seq;
        s->oo[s->ooCount].len = (uint16_t) len;
        s->oo[s->ooCount].body = copy;
        s->ooCount++;
      }
      continue;
    }
    ok = deliver(r,s,body,len);
    s->recvNext++;
    /* and whatever was waiting on it */
    int found = 1;
    while ( ok && found )
    {
      found = 0;
      for (uint32_t k=0; k<s->ooCount; k++)
      {
        if (s->oo[k].seq==s->recvNext)
        {
          ok = deliver(r,s,s->oo[k].body,s->oo[k].len);
          free(s->oo[k].body);
          s->oo[k] = s->oo[--s->ooCount];
          s->recvNext++;
          found = 1;
          break;
        }
      }
    }
  }
  atomic_store_explicit(&s->ackForPeer,s->recvNext,memory_order_relaxed);

  if ( (!ok) || (s->rateMsgs>MAX_MSGS_TICK) || (s->rateBytes>MAX_BYTES_TICK) ) { close_session(r,s,1); }
}

static void on_connect(struct rx * r,const uint8_t * d,uint32_t n,const struct sockaddr_in * from)
{
  if (n<17) { return; }
  uint64_t nonce  = rd_u64(d+1);
  uint64_t cookie = rd_u64(d+9);
  uint64_t key    = addr_key(from);
  uint64_t e      = cookie_epoch();
  if ( (cookie!=make_cookie(key,nonce,e)) && (cookie!=make_cookie(key,nonce,e-1)) ) { return; }

  uint8_t a[13];
  a[0] = K_ACCEPT;
  wr_u64(a+1,nonce);

  struct session * old = find_session(r,key);
  if (old!=0)
  {
    if (old->nonce==nonce)
    {
      /* our ACCEPT was lost : say it again */
      wr_u32(a+9,old->id);
      reply(r,from,a,13);
      return;
    }
    close_session(r,old,0);            /* a new connection from the same address */
  }

  struct session * s = (struct session *) calloc(1,sizeof(struct session));
  if (s==0) { return; }
  s->id       = (uint32_t) make_cookie(key,nonce,~0ULL) | 1u;
  s->sock     = (uint16_t) r->idx;
  s->addr     = *from;
  s->nonce    = nonce;
  s->addrKey  = key;
  s->lastRx   = now_ns();
  s->recvNext = 1;
  s->nextSeq  = 1;
  s->slot     = -1;
  atomic_store(&s->ackForPeer,1);
  atomic_store(&s->peerAck,1);

  uint32_t h = table_slot(r,key);
  s->hashNext = r->table[h];
  r->table[h] = s;
  if (r->listCount==r->listCap)
  {
    r->listCap = (r->listCap==0) ? 1024 : r->listCap*2;
    r->list = (struct session **) realloc(r->list,sizeof(struct session *)*r->listCap);
    if (r->list==0) { fprintf(stderr,"starfall: out of memory for sessions\n"); abort(); }
  }
  s->listIndex = r->listCount;
  r->list[r->listCount++] = s;

  push_event(r,EV_OPEN,s);
  atomic_fetch_add_explicit(&netStats.accepted,1,memory_order_relaxed);

  wr_u32(a+9,s->id);
  reply(r,from,a,13);
}

static void on_datagram(struct rx * r,const uint8_t * d,uint32_t n,const struct sockaddr_in * from)
{
  if (n==0) { return; }
  switch (d[0])
  {
    case K_HELLO :
      if (n>=HELLO_MIN)
      {
        /* stateless , and smaller than the HELLO , so a spoofed address gets no amplification */
        uint8_t c[17];
        uint64_t nonce = rd_u64(d+1);
        c[0] = K_CHALLENGE;
        wr_u64(c+1,nonce);
        wr_u64(c+9,make_cookie(addr_key(from),nonce,cookie_epoch()));
        reply(r,from,c,17);
      }
      break;
    case K_CONNECT : on_connect(r,d,n,from); break;
    case K_DATA    : on_data(r,d,n,from);    break;
    case K_BYE :
      if (n>=5)
      {
        struct session * s = find_session(r,addr_key(from));
        if ( (s!=0) && (rd_u32(d+1)==s->id) ) { close_session(r,s,0); }
      }
      break;
    default : break;
  }
}

static void sweep(struct rx * r)
{
  int64_t now = now_ns();
  /* backwards , because closing moves the last session into the closed one's place */
  for (uint32_t i=r->listCount; i>0; i--)
  {
    struct session * s = r->list[i-1];
    if ( atomic_load_explicit(&s->kill,memory_order_relaxed) || (now-s->lastRx>IDLE_TIMEOUT_NS) ) { close_session(r,s,1); }
  }
}

static void hand_over(struct rx * r)
{
  if (r->localCount==0) { return; }
  pthread_mutex_lock(&r->lock);
  if (r->inboxCount+r->localCount>r->inboxCap)
  {
    uint32_t cap = (r->inboxCap==0) ? 1024 : r->inboxCap;
    while (cap<r->inboxCount+r->localCount) { cap*=2; }
    struct event * in = (struct event *) realloc(r->inbox,sizeof(struct event)*cap);
    if (in==0) { pthread_mutex_unlock(&r->lock); fprintf(stderr,"starfall: out of memory for the inbox\n"); abort(); }
    r->inbox = in;
    r->inboxCap = cap;
  }
  memcpy(r->inbox+r->inboxCount,r->local,sizeof(struct event)*r->localCount);
  r->inboxCount += r->localCount;
  pthread_mutex_unlock(&r->lock);
  r->localCount = 0;
}

#define RX_BATCH 64
#define RX_BUF   2048
#define RX_NAP_NS 2000000L

/* A receive thread looks after a run of ports ( RX_THREADS , default 2 , so 8 ports each ) : it reads each of
 * them in turn without waiting. After a pass that found something it naps 2 ms ( unless a port filled a whole
 * batch ) , so the next pass reads batches instead of a datagram or two per port : without the nap , with every
 * client sending 20 moves a second , both threads spun flat out on two of the 8 CPUs. When a whole pass found
 * nothing it sleeps in poll ( at most 10 ms , so sweeps and hand-overs still happen when nobody is talking ). Each port's sessions are still touched by one
 * thread only. 16 threads , one per port , spent the 8 CPUs' time waking up for a few datagrams each. */
struct rxgroup { unsigned int first,count; };

static void * rx_main(void * arg)
{
  const struct rxgroup * g = (const struct rxgroup *) arg;
  struct mmsghdr msgs[RX_BATCH];
  struct iovec iov[RX_BATCH];
  struct sockaddr_in from[RX_BATCH];
  struct pollfd pfd[MAX_PORTS];
  uint8_t * bufs = (uint8_t *) malloc(RX_BATCH*RX_BUF);
  if (bufs==0) { fprintf(stderr,"starfall: out of memory for receive buffers\n"); abort(); }
  for (unsigned int j=0; j<g->count; j++) { pfd[j].fd = rxs[g->first+j].fd; pfd[j].events = POLLIN; }
  int64_t lastSweep = now_ns();

  for (;;)
  {
    int any = 0 , full = 0;
    for (unsigned int j=0; j<g->count; j++)
    {
      struct rx * r = &rxs[g->first+j];
      for (int i=0; i<RX_BATCH; i++)
      {
        iov[i].iov_base = bufs+i*RX_BUF;
        iov[i].iov_len  = RX_BUF;
        memset(&msgs[i].msg_hdr,0,sizeof(msgs[i].msg_hdr));
        msgs[i].msg_hdr.msg_name    = &from[i];
        msgs[i].msg_hdr.msg_namelen = sizeof(from[i]);
        msgs[i].msg_hdr.msg_iov     = &iov[i];
        msgs[i].msg_hdr.msg_iovlen  = 1;
      }
      int got = recvmmsg(r->fd,msgs,RX_BATCH,MSG_DONTWAIT,0);
      if (got<=0) { continue; }
      any = 1;
      if (got==RX_BATCH) { full = 1; }
      uint64_t bytes = 0;
      for (int i=0; i<got; i++)
      {
        bytes += msgs[i].msg_len;
        if (msgs[i].msg_hdr.msg_flags & MSG_TRUNC) { continue; }    /* no client sends that much */
        if (from[i].sin_family!=AF_INET) { continue; }
        on_datagram(r,bufs+i*RX_BUF,msgs[i].msg_len,&from[i]);
      }
      atomic_fetch_add_explicit(&netStats.bytesIn,bytes,memory_order_relaxed);
      atomic_fetch_add_explicit(&netStats.datagramsIn,(uint64_t) got,memory_order_relaxed);
    }
    int64_t now = now_ns();
    const int sweepNow = (now-lastSweep>=50000000LL);
    if (sweepNow) { lastSweep = now; }
    for (unsigned int j=0; j<g->count; j++)
    {
      struct rx * r = &rxs[g->first+j];
      if (sweepNow) { sweep(r); }
      hand_over(r);
    }
    if (!any) { poll(pfd,g->count,10); }
    else if (!full) { struct timespec nap = { 0 , RX_NAP_NS }; nanosleep(&nap,0); }   /* let a batch build up */
  }
  return 0;
}

void net_drain(struct event ** out,uint32_t * count,uint32_t * cap)
{
  unsigned int n = nports + atomic_load_explicit(&nextra,memory_order_acquire);
  for (unsigned int i=0; i<n; i++)
  {
    struct rx * r = &rxs[i];
    pthread_mutex_lock(&r->lock);
    if (r->inboxCount>0)
    {
      if (*count+r->inboxCount>*cap)
      {
        uint32_t c = (*cap==0) ? 4096 : *cap;
        while (c<*count+r->inboxCount) { c*=2; }
        struct event * e = (struct event *) realloc(*out,sizeof(struct event)*c);
        if (e==0) { pthread_mutex_unlock(&r->lock); fprintf(stderr,"starfall: out of memory draining events\n"); abort(); }
        *out = e;
        *cap = c;
      }
      memcpy(*out+*count,r->inbox,sizeof(struct event)*r->inboxCount);
      *count += r->inboxCount;
      r->inboxCount = 0;
    }
    pthread_mutex_unlock(&r->lock);
  }
}

void net_free_session(struct session * s)
{
  if (s->ws) { ws_conn_free(s->ws); }
  for (uint32_t i=0; i<s->relCount; i++) { free(s->rel[(s->relHead+i) % s->relCap].body); }
  free(s->rel);
  free(s);
}

int net_start(const char * bindAddr,unsigned int port,unsigned int ports)
{
  if ( (ports==0) || (ports>MAX_PORTS) ) { fprintf(stderr,"starfall: %u ports is not a sensible number\n",ports); return 0; }
  netStart = now_ns();

  /* a fresh secret per run for the cookies */
  FILE * f = fopen("/dev/urandom","rb");
  if ( (f==0) || (fread(cookieKey,sizeof(cookieKey),1,f)!=1) )
  {
    cookieKey[0] = (uint64_t) now_ns() * 0x9E3779B97F4A7C15ULL;
    cookieKey[1] = (uint64_t) getpid() * 0xBF58476D1CE4E5B9ULL ^ cookieKey[0];
  }
  if (f) { fclose(f); }

  for (unsigned int i=0; i<ports; i++)
  {
    int fd = socket(AF_INET,SOCK_DGRAM,0);
    if (fd<0) { perror("starfall: socket"); return 0; }
    int big = 32<<20;
    setsockopt(fd,SOL_SOCKET,SO_SNDBUF,&big,sizeof(big));
    setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&big,sizeof(big));
    /* Don't fragment : our datagrams are small enough , and it spares the kernel an IP id per datagram */
    int pmtu = IP_PMTUDISC_DO;
    setsockopt(fd,IPPROTO_IP,IP_MTU_DISCOVER,&pmtu,sizeof(pmtu));

    struct sockaddr_in a;
    memset(&a,0,sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port   = htons((uint16_t) (port+i));
    if (inet_pton(AF_INET,bindAddr,&a.sin_addr)!=1) { fprintf(stderr,"starfall: bad bind address %s\n",bindAddr); return 0; }
    if (bind(fd,(struct sockaddr *) &a,sizeof(a))!=0)
    {
      fprintf(stderr,"starfall: cannot bind udp %s:%u : %s\n",bindAddr,port+i,strerror(errno));
      return 0;
    }
    socks[i] = fd;
  }
  nports = ports;

  for (unsigned int i=0; i<ports; i++)
  {
    struct rx * r = &rxs[i];
    memset(r,0,sizeof(*r));
    r->idx = i;
    r->fd = socks[i];
    r->tableBits = 16;
    r->table = (struct session **) calloc((size_t) 1<<r->tableBits,sizeof(struct session *));
    if (r->table==0) { fprintf(stderr,"starfall: out of memory\n"); return 0; }
    pthread_mutex_init(&r->lock,0);
  }
  static struct rxgroup groups[MAX_PORTS];
  unsigned int threads = rxThreads;
  if (threads<1) { threads = 1; }
  if (threads>ports) { threads = ports; }
  for (unsigned int t=0,first=0; t<threads; t++)
  {
    unsigned int n = ports/threads + ((t<ports%threads) ? 1u : 0u);
    groups[t].first = first;
    groups[t].count = n;
    first += n;
    pthread_t th;
    if (pthread_create(&th,0,rx_main,&groups[t])!=0) { fprintf(stderr,"starfall: cannot start a receive thread\n"); return 0; }
    char name[16];
    snprintf(name,sizeof(name),"udp-rx-%u",t);
    pthread_setname_np(th,name);
    pthread_detach(th);
  }
  nrxThreads = threads;
  return 1;
}

/* ------------------------------------------------------------------ other transports ( ws.c )
 *
 * A transport with its own thread gets an inbox of its own , drained with the ports' , and opens , feeds and
 * closes sessions through these. Its sessions go through the very same frame parser , rate limits and game
 * as UDP ones ; only the send side differs ( tx_client hands them to ws_send ). */
struct rx * net_rx_extra(void)
{
  unsigned int k = atomic_load(&nextra);
  if (k>=MAX_EXTRA_RX) { return 0; }
  struct rx * r = &rxs[nports+k];
  memset(r,0,sizeof(*r));
  r->idx = nports+k;
  r->fd = -1;
  pthread_mutex_init(&r->lock,0);
  atomic_store_explicit(&nextra,k+1,memory_order_release);
  return r;
}

struct session * net_session_open(struct rx * r,struct wsconn * ws,uint32_t id)
{
  struct session * s = (struct session *) calloc(1,sizeof(struct session));
  if (s==0) { return 0; }
  s->id       = id;
  s->ws       = ws;
  s->lastRx   = now_ns();
  s->recvNext = 1;
  s->nextSeq  = 1;
  s->slot     = -1;
  atomic_store(&s->ackForPeer,1);
  atomic_store(&s->peerAck,1);
  push_event(r,EV_OPEN,s);
  atomic_fetch_add_explicit(&netStats.accepted,1,memory_order_relaxed);
  return s;
}

int net_session_frames(struct rx * r,struct session * s,const uint8_t * d,uint32_t n)
{
  if (atomic_load_explicit(&s->kill,memory_order_relaxed)) { return 0; }
  s->lastRx = now_ns();
  uint32_t tick = atomic_load_explicit(&currentTick,memory_order_relaxed);
  if (s->rateTick!=tick) { s->rateTick=tick; s->rateMsgs=0; s->rateBytes=0; }
  s->rateBytes += n;
  atomic_fetch_add_explicit(&netStats.bytesIn,n,memory_order_relaxed);
  int ok = deliver(r,s,d,n);
  return ok && (s->rateMsgs<=MAX_MSGS_TICK) && (s->rateBytes<=MAX_BYTES_TICK);
}

void net_session_gone(struct rx * r,struct session * s)
{
  atomic_store_explicit(&s->kill,1,memory_order_relaxed);
  push_event(r,EV_CLOSE,s);
  atomic_fetch_add_explicit(&netStats.closed,1,memory_order_relaxed);
}

void net_rx_hand_over(struct rx * r) { hand_over(r); }

/* ------------------------------------------------------------------ send side */

#define TX_BATCH  32                    /* clients per sendmmsg                                    */
#define MAX_SEGS  40                    /* datagrams per GSO message ( the kernel allows 64 , 64 KB ) */
#define TX_POOL   1024

struct txout
{
  const uint8_t * data;
  uint32_t len;
  uint32_t segs;
  struct sockaddr_in addr;
  struct buf * owner;                   /* returned to the pool once sent ( on one entry per buffer ) */
};

struct tx
{
  struct txout q[MAX_PORTS][TX_BATCH];
  uint32_t qn[MAX_PORTS];
  struct buf * pool[TX_POOL];
  uint32_t poolCount;
  uint64_t bytes,datagrams,drops;
  uint64_t sendNs;                      /* time spent inside sendmmsg , for the profile line ( wall clock ) ... */
  uint64_t sendCpuNs;                   /* ... and the CPU this thread used in it ( less any time it was preempted ) */
};

/* Whether the kernel takes UDP_SEGMENT. It is switched off for good the first time a GSO send is refused. */
static _Atomic int gsoOK = 1;

struct tx * tx_new(void)
{
  struct tx * t = (struct tx *) calloc(1,sizeof(struct tx));
  if (t==0) { fprintf(stderr,"starfall: out of memory\n"); abort(); }
  return t;
}

static struct buf * tx_buf(struct tx * t)
{
  struct buf * b;
  if (t->poolCount>0) { b = t->pool[--t->poolCount]; }
  else
  {
    b = (struct buf *) calloc(1,sizeof(struct buf));
    if (b==0) { fprintf(stderr,"starfall: out of memory\n"); abort(); }
  }
  b->len = 0;
  return b;
}

static void tx_release(struct tx * t,struct buf * b)
{
  if (t->poolCount<TX_POOL) { t->pool[t->poolCount++] = b; return; }
  free(b->p);
  free(b);
}

/* Every datagram as its own message , for a kernel without GSO. */
static void send_plain(int fd,const struct txout * q,uint32_t n,struct tx * t)
{
  struct mmsghdr m[64];
  struct iovec iov[64];
  uint32_t k = 0;
  for (uint32_t i=0; i<n; i++)
  {
    for (uint32_t off=0; off<q[i].len; off+=DGRAM_MAX)
    {
      uint32_t len = q[i].len-off;
      if (len>DGRAM_MAX) { len=DGRAM_MAX; }
      iov[k].iov_base = (void *) (q[i].data+off);
      iov[k].iov_len  = len;
      memset(&m[k].msg_hdr,0,sizeof(m[k].msg_hdr));
      m[k].msg_hdr.msg_name    = (void *) &q[i].addr;
      m[k].msg_hdr.msg_namelen = sizeof(q[i].addr);
      m[k].msg_hdr.msg_iov     = &iov[k];
      m[k].msg_hdr.msg_iovlen  = 1;
      if (++k==64 || ( (i==n-1) && (off+DGRAM_MAX>=q[i].len) ))
      {
        uint32_t done = 0;
        while (done<k)
        {
          int r = sendmmsg(fd,m+done,k-done,0);
          if (r<0) { if (errno==EINTR) { continue; } t->drops += k-done; break; }
          for (int j=0; j<r; j++) { t->bytes += m[done+j].msg_len; }
          t->datagrams += (uint64_t) r;
          done += (uint32_t) r;
        }
        k = 0;
      }
    }
  }
}

static void send_batch(int fd,struct txout * q,uint32_t n,struct tx * t)
{
  if (!atomic_load_explicit(&gsoOK,memory_order_relaxed)) { send_plain(fd,q,n,t); return; }

  struct mmsghdr m[TX_BATCH];
  struct iovec iov[TX_BATCH];
  union { char buf[CMSG_SPACE(sizeof(uint16_t))]; struct cmsghdr align; } ctl[TX_BATCH];
  for (uint32_t i=0; i<n; i++)
  {
    iov[i].iov_base = (void *) q[i].data;
    iov[i].iov_len  = q[i].len;
    memset(&m[i].msg_hdr,0,sizeof(m[i].msg_hdr));
    m[i].msg_hdr.msg_name    = &q[i].addr;
    m[i].msg_hdr.msg_namelen = sizeof(q[i].addr);
    m[i].msg_hdr.msg_iov     = &iov[i];
    m[i].msg_hdr.msg_iovlen  = 1;
    if (q[i].segs>1)
    {
      m[i].msg_hdr.msg_control    = ctl[i].buf;
      m[i].msg_hdr.msg_controllen = sizeof(ctl[i].buf);
      struct cmsghdr * c = CMSG_FIRSTHDR(&m[i].msg_hdr);
      c->cmsg_level = SOL_UDP;
      c->cmsg_type  = UDP_SEGMENT;
      c->cmsg_len   = CMSG_LEN(sizeof(uint16_t));
      uint16_t gso = DGRAM_MAX;
      memcpy(CMSG_DATA(c),&gso,sizeof(gso));
    }
  }
  uint32_t done = 0;
  while (done<n)
  {
    int r = sendmmsg(fd,m+done,n-done,0);
    if (r<0)
    {
      if (errno==EINTR) { continue; }
      if ( (errno==EIO) || (errno==EINVAL) || (errno==ENOPROTOOPT) || (errno==EOPNOTSUPP) )
      {
        /* a kernel ( or a device ) that will not do UDP GSO : send these , and everything after , one by one */
        if (q[done].segs>1)
        {
          if (atomic_exchange(&gsoOK,0)) { fprintf(stderr,"starfall: UDP GSO refused ( %s ) , sending datagrams one by one\n",strerror(errno)); }
          send_plain(fd,q+done,n-done,t);
          return;
        }
      }
      for (uint32_t i=done; i<n; i++) { t->drops += q[i].segs; }
      return;
    }
    for (int j=0; j<r; j++)
    {
      t->bytes += m[done+j].msg_len;
      t->datagrams += q[done+j].segs;
    }
    done += (uint32_t) r;
  }
}

static void flush_port(struct tx * t,unsigned int port)
{
  uint32_t n = t->qn[port];
  if (n==0) { return; }
  int64_t t0 = now_ns() , c0 = thread_cpu_ns();
  send_batch(socks[port],t->q[port],n,t);
  t->sendNs += (uint64_t) (now_ns()-t0);
  t->sendCpuNs += (uint64_t) (thread_cpu_ns()-c0);
  for (uint32_t i=0; i<n; i++) { if (t->q[port][i].owner) { tx_release(t,t->q[port][i].owner); } }
  t->qn[port] = 0;
}

uint64_t tx_take_send_ns(struct tx * t) { uint64_t v = t->sendNs; t->sendNs = 0; return v; }
uint64_t tx_take_send_cpu_ns(struct tx * t) { uint64_t v = t->sendCpuNs; t->sendCpuNs = 0; return v; }
uint64_t tx_send_ns(const struct tx * t) { return t->sendNs; }

void tx_flush(struct tx * t)
{
  for (unsigned int i=0; i<nports; i++) { flush_port(t,i); }
  if (t->bytes)     { atomic_fetch_add_explicit(&netStats.bytesOut,t->bytes,memory_order_relaxed); t->bytes=0; }
  if (t->datagrams) { atomic_fetch_add_explicit(&netStats.datagramsOut,t->datagrams,memory_order_relaxed); t->datagrams=0; }
  if (t->drops)     { atomic_fetch_add_explicit(&netStats.txDrops,t->drops,memory_order_relaxed); t->drops=0; }
}

static void tx_queue(struct tx * t,unsigned int port,const struct sockaddr_in * addr,const uint8_t * data,uint32_t len,uint32_t segs,struct buf * owner)
{
  struct txout * o = &t->q[port][t->qn[port]++];
  o->data  = data;
  o->len   = len;
  o->segs  = segs;
  o->addr  = *addr;
  o->owner = owner;
  if (t->qn[port]==TX_BATCH) { flush_port(t,port); }
}

/* Packs one client's tick into DGRAM_MAX-byte segments of one buffer ( the last may be shorter ). */
struct packer
{
  struct buf * b;
  uint32_t start;                       /* where the current datagram begins */
  uint32_t nrelAt;
  uint16_t n;
  uint32_t segs;
  uint32_t sid,ack,tick,relNext;
};

static void pk_open(struct packer * k)
{
  struct buf * b = k->b;
  k->start = b->len;
  buf_need(b,DATA_HDR);
  uint8_t * h = b->p+b->len;
  h[0] = K_DATA;
  wr_u32(h+1,k->sid);
  wr_u32(h+5,k->ack);
  wr_u32(h+9,k->tick);
  wr_u32(h+13,k->relNext);
  h[17] = (uint8_t) k->segs;
  h[18] = 0;
  wr_u16(h+19,0);
  b->len += DATA_HDR;
  k->nrelAt = k->start+19;
  k->n = 0;
  k->segs++;
}

static inline uint32_t pk_room(const struct packer * k) { return DGRAM_MAX-(k->b->len-k->start); }
static inline int pk_has_content(const struct packer * k) { return (k->b->len-k->start)>DATA_HDR; }

/* Close the current datagram , zero-padded to full size so GSO can cut equal segments , and open the next. */
static void pk_next(struct packer * k)
{
  struct buf * b = k->b;
  wr_u16(b->p+k->nrelAt,k->n);
  uint32_t end = k->start+DGRAM_MAX;
  buf_need(b,end-b->len);
  memset(b->p+b->len,0,end-b->len);
  b->len = end;
  pk_open(k);
}

static void pk_rel(struct packer * k,uint32_t seq,const uint8_t * body,uint32_t len)
{
  if ( (REL_HDR+len>pk_room(k)) && pk_has_content(k) ) { pk_next(k); }
  struct buf * b = k->b;
  buf_need(b,REL_HDR+len);
  wr_u32(b->p+b->len,seq);
  wr_u16(b->p+b->len+4,(uint16_t) len);
  memcpy(b->p+b->len+REL_HDR,body,len);
  b->len += REL_HDR+len;
  k->n++;
}

/* Unreliable frames ; a STATE frame is split by record to fill each datagram. */
static void pk_unrel(struct packer * k,const uint8_t * f,uint32_t total)
{
  uint32_t p = 0;
  while (p+2<=total)
  {
    uint32_t len = 2u+rd_u16(f+p);
    const uint8_t * fr = f+p;
    p += len;
    if (len<=pk_room(k)) { buf_bytes(k->b,fr,len); continue; }
    if (fr[2]==S_STATE)
    {
      const uint8_t * tick = fr+3;
      const uint8_t * recs = fr+STATE_HDR;
      uint32_t left = (len-STATE_HDR)/STATE_RECORD;
      while (left>0)
      {
        uint32_t room = pk_room(k);
        uint32_t fit = (room>STATE_HDR) ? (room-STATE_HDR)/STATE_RECORD : 0;
        if (fit==0) { pk_next(k); continue; }
        if (fit>left) { fit=left; }
        struct buf * b = k->b;
        buf_need(b,STATE_HDR+fit*STATE_RECORD);
        uint8_t * o = b->p+b->len;
        wr_u16(o,(uint16_t) (1+4+2+fit*STATE_RECORD));
        o[2] = S_STATE;
        memcpy(o+3,tick,4);
        wr_u16(o+7,(uint16_t) fit);
        memcpy(o+STATE_HDR,recs,fit*STATE_RECORD);
        b->len += STATE_HDR+fit*STATE_RECORD;
        recs += fit*STATE_RECORD;
        left -= fit;
      }
    } else
    {
      if (pk_has_content(k)) { pk_next(k); }
      buf_bytes(k->b,fr,len);
    }
  }
}

static uint32_t pk_finish(struct packer * k)
{
  wr_u16(k->b->p+k->nrelAt,k->n);
  /* now we know how many datagrams this tick took */
  for (uint32_t i=0; i<k->segs; i++) { k->b->p[i*DGRAM_MAX+NSEG_AT] = (uint8_t) k->segs; }
  return k->segs;
}

static void rel_push(struct session * s,const uint8_t * body,uint32_t len)
{
  if (s->relCount==s->relCap)
  {
    uint32_t cap = (s->relCap==0) ? 8 : s->relCap*2;
    struct relmsg * r = (struct relmsg *) malloc(sizeof(struct relmsg)*cap);
    if (r==0) { fprintf(stderr,"starfall: out of memory for reliable messages\n"); abort(); }
    for (uint32_t i=0; i<s->relCount; i++) { r[i] = s->rel[(s->relHead+i) % s->relCap]; }
    free(s->rel);
    s->rel = r;
    s->relCap = cap;
    s->relHead = 0;
  }
  uint8_t * copy = (uint8_t *) malloc(len);
  if (copy==0) { fprintf(stderr,"starfall: out of memory for a reliable message\n"); abort(); }
  memcpy(copy,body,len);
  struct relmsg * m = &s->rel[(s->relHead+s->relCount) % s->relCap];
  m->seq = s->nextSeq++;
  m->sentTick = REL_NEVER;
  m->len = (uint16_t) len;
  m->body = copy;
  s->relCount++;
  s->outBytes += len;
}

uint32_t tx_client(struct tx * t,struct session * s,const uint8_t * rel,uint32_t relLen,const uint8_t * unrel,uint32_t unrelLen,uint32_t tick)
{
  if (atomic_load_explicit(&s->kill,memory_order_relaxed)) { return 0; }

  /* a WebSocket client : TCP already orders and delivers , so the frames just go out as one message */
  if (s->ws)
  {
    uint32_t n = ws_send(s,rel,relLen,unrel,unrelLen);
    t->bytes += n;
    return n;
  }

  /* let go of what the client has acked */
  uint32_t ack = atomic_load_explicit(&s->peerAck,memory_order_acquire);
  while ( (s->relCount>0) && ((int32_t)(s->rel[s->relHead].seq-ack)<0) )
  {
    struct relmsg * m = &s->rel[s->relHead];
    s->outBytes -= m->len;
    free(m->body);
    s->relHead = (s->relHead+1) % s->relCap;
    s->relCount--;
  }

  /* this tick's reliable frames , in messages of whole frames of at most REL_MAX bytes */
  uint32_t start = 0 , p = 0;
  while (p+2<=relLen)
  {
    uint32_t len = 2u+rd_u16(rel+p);
    if ( (p+len-start>REL_MAX) && (p>start) ) { rel_push(s,rel+start,p-start); start=p; }
    p += len;
  }
  if (p>start) { rel_push(s,rel+start,p-start); }

  if (s->outBytes>MAX_BACKLOG)
  {
    /* the client stopped acking : drop it */
    atomic_fetch_add_explicit(&netStats.slowKicks,1,memory_order_relaxed);
    atomic_store_explicit(&s->kill,1,memory_order_relaxed);
    return 0;
  }

  struct buf * b = tx_buf(t);
  struct packer k;
  k.b = b;
  k.segs = 0;
  k.sid = s->id;
  k.ack = atomic_load_explicit(&s->ackForPeer,memory_order_relaxed);
  k.tick = tick;
  k.relNext = s->nextSeq;
  pk_open(&k);
  for (uint32_t i=0; i<s->relCount; i++)
  {
    struct relmsg * m = &s->rel[(s->relHead+i) % s->relCap];
    if ( (m->sentTick!=REL_NEVER) && (tick-m->sentTick<RESEND_TICKS) ) { continue; }
    pk_rel(&k,m->seq,m->body,m->len);
    m->sentTick = tick;
  }
  pk_unrel(&k,unrel,unrelLen);
  uint32_t segs = pk_finish(&k);
  uint32_t total = b->len;

  if (segs>255)
  {
    /* nseg is one byte : a tick this big cannot be described , and no real view comes near it */
    t->drops += segs;
    tx_release(t,b);
    return 0;
  }
  if (segs<=MAX_SEGS)
  {
    tx_queue(t,s->sock,&s->addr,b->p,b->len,segs,b);
  } else
  {
    /* too many segments for one GSO message : the same buffer , in slices ; the last one owns it */
    for (uint32_t off=0; off<b->len; off+=MAX_SEGS*DGRAM_MAX)
    {
      uint32_t len = b->len-off;
      if (len>MAX_SEGS*DGRAM_MAX) { len=MAX_SEGS*DGRAM_MAX; }
      uint32_t n = (len+DGRAM_MAX-1)/DGRAM_MAX;
      int last = (off+len>=b->len);
      tx_queue(t,s->sock,&s->addr,b->p+off,len,n,last ? b : 0);
    }
  }
  return total;
}
