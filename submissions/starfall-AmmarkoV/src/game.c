/*
 * The world of Starfall , and the tick loop that runs it.
 *
 * One thread owns the world and runs every tick ( 20 Hz ) :
 *   1. drain   every event the receive threads queued ( joins , moves , USEs , chat , leaves )
 *   2. sim     move everyone exactly 5 units , move the starfall ( the core hotspot ) when its minute is up
 *   3. grid    a counting sort of every player into 25-unit cells , with each player's 13-byte STATE record
 *              encoded once , in cell order , next to their position
 *   4. fan-out every viewer's update , built and sent in parallel by the worker pool ( the tick thread is
 *              one of the workers ) : who entered and left their view , the records due this tick , their
 *              own TICK_END , packed and handed to the kernel with sendmmsg + UDP GSO by the same worker
 *
 * Players are stored as flat arrays indexed by slot ( struct-of-arrays ) , so the fan-out's hot loop reads
 * positions in order from the grid and touches nothing else but one stamp per neighbour in range.
 *
 * Built with -ffp-contract=off : the bots recompute every step in f32 , and a fused multiply-add would round
 * differently from the x + 5*dx they compute.
 */
#include "starfall.h"
#include "simd.h"

#include <math.h>
#include <stdio.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ USE ( data/core.json ) */
#define USE_OUTCOMES 6
static const uint32_t useWeight[USE_OUTCOMES] = { 600 , 250 , 100 , 40 , 9 , 1 };
static const uint64_t useReward[USE_OUTCOMES] = { 1 , 5 , 25 , 100 , 1000 , 10000 };

/* ------------------------------------------------------------------ splitmix64 ( docs/CORE.md ) */
static inline uint64_t sm_next(uint64_t * s)
{
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
static inline double sm_f64(uint64_t * s) { return (double) (sm_next(s) >> 11) * (1.0 / 9007199254740992.0); }

/* ------------------------------------------------------------------ the hotspot : the starfall */
static uint64_t hsRng;
static uint64_t hsK;
static double hsX,hsY;

/* fold a coordinate back into [500 , 9500] , as docs/CORE.md -> The hotspot path */
static double reflect(double v)
{
  const double lo = HOTSPOT_MARGIN , span = (double) WORLD_SIZE - 2.0*HOTSPOT_MARGIN;
  double t = fmod(v-lo,2.0*span);
  if (t<0.0) { t += 2.0*span; }
  if (t>span) { t = 2.0*span-t; }
  return lo+t;
}

/* The open map ( no terrain file ) : every cell allows a hotspot layer , so the first draw always stands. */
static void hotspot_init(uint64_t seed)
{
  hsRng = seed;
  hsK = 0;
  double u = sm_f64(&hsRng);
  double v = sm_f64(&hsRng);
  hsX = HOTSPOT_MARGIN + ((double) WORLD_SIZE - 2.0*HOTSPOT_MARGIN) * u;
  hsY = HOTSPOT_MARGIN + ((double) WORLD_SIZE - 2.0*HOTSPOT_MARGIN) * v;
}

static void hotspot_advance(void)
{
  double a = 2.0 * M_PI * sm_f64(&hsRng);
  double x0 = hsX , y0 = hsY;
  hsX = reflect(x0 + cos(a)*HOTSPOT_JUMP);
  hsY = reflect(y0 + sin(a)*HOTSPOT_JUMP);
  hsK++;
}

/* ------------------------------------------------------------------ players , struct-of-arrays */
struct view
{
  uint64_t * vis;                       /* ( slot << 32 | id ) of everyone in view last tick */
  uint64_t * visNew;
  uint32_t visCount,visCap,visNewCount,visNewCap;
  struct buf ev;                        /* this tick's reliable frames for this player */
  struct buf unrel;                     /* this tick's STATE and TICK_END */
};

struct player
{
  uint64_t balance;                     /* USE's own running total ( never spent ) */
  uint32_t lastUse;
  uint32_t foragingUntil;
  uint32_t emoteUntil;
  uint32_t chatReady;
  int32_t chatIdx;                      /* this tick's chat line , or -1 */
  uint8_t used;
  uint8_t emote;
  uint8_t nameLen;
  char name[NAME_MAX_BYTES+1];
};

static uint32_t tick = 0;
static uint32_t maxSlot = 0;            /* every slot ever used is below this */
static uint32_t online = 0;
static uint32_t nextId = 1;
static uint64_t rng;

static uint8_t  alive[MAX_SLOTS];
static uint32_t ids[MAX_SLOTS];
static float    xs[MAX_SLOTS] __attribute__((aligned(64))),ys[MAX_SLOTS] __attribute__((aligned(64)));
static float    dxs[MAX_SLOTS] __attribute__((aligned(64))),dys[MAX_SLOTS] __attribute__((aligned(64)));
static uint32_t moveSeq[MAX_SLOTS];
static uint8_t  flags[MAX_SLOTS];
static struct session * sessOf[MAX_SLOTS];
static struct view views[MAX_SLOTS];
static struct player players[MAX_SLOTS];
static uint32_t freeSlots[MAX_SLOTS];
static uint32_t freeCount = 0;

/* sessions that connected but have not said HELLO yet */
static struct session ** pending = 0;
static uint32_t pendingCount = 0,pendingCap = 0;

/* chat lines said this tick */
#define MAX_CHATS 4096
static struct { char text[121]; uint8_t len; uint32_t slot; } chats[MAX_CHATS];
static uint32_t chatCount = 0;

static struct buf bcast;                /* this tick's frames for everyone */
static struct buf boardFrame;           /* the latest leaderboard , for players who join */

static uint64_t statUses = 0,statMythics = 0,statLegendaries = 0;

/* ------------------------------------------------------------------ the grid */
#define GF_DUE  1                       /* this player's 5 Hz turn for the far ring */
#define GF_CHAT 2                       /* said something this tick */

static uint32_t cellStart[GRID*GRID+1];
static uint32_t cellFill[GRID*GRID];
static uint32_t cellOf[MAX_SLOTS] __attribute__((aligned(64)));
static uint32_t gSlot[MAX_SLOTS];
static uint32_t gId[MAX_SLOTS];
static float    gX[MAX_SLOTS] __attribute__((aligned(64))),gY[MAX_SLOTS] __attribute__((aligned(64)));
static uint8_t  gFl[MAX_SLOTS];
static uint8_t  gRec[MAX_SLOTS][16] __attribute__((aligned(64)));    /* the 13-byte STATE record , padded to 16 */

#if SIMD_AVX2
uint32_t simdPackLUT[256][8];
#endif

static inline uint32_t cell_of(float v)
{
  int c = (int) (v / CELL);
  if (c<0) { c=0; }
  if (c>GRID-1) { c=GRID-1; }
  return (uint32_t) c;
}

/* ------------------------------------------------------------------ helpers */
static void reject(uint32_t slot,uint8_t op,uint8_t reason)
{
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_REJECT);
  buf_u8(b,op);
  buf_u8(b,reason);
  frame_end(b,a);
}

static void put_hotspot(struct buf * b)
{
  uint32_t a = frame_begin(b,S_HOTSPOT);
  buf_u32(b,tick);
  buf_f32(b,(float) hsX);
  buf_f32(b,(float) hsY);
  buf_f32(b,HOTSPOT_RADIUS);
  frame_end(b,a);
}

static void put_feed(struct buf * b,uint8_t type,uint32_t slot,uint16_t outcome)
{
  uint32_t a = frame_begin(b,S_FEED);
  buf_u8(b,type);
  if (slot==0xFFFFFFFFu) { buf_u32(b,0); buf_str(b,"",0); }
  else { buf_u32(b,ids[slot]); buf_str(b,players[slot].name,players[slot].nameLen); }
  buf_u16(b,outcome);
  frame_end(b,a);
}

static void vis_push(struct view * v,uint64_t e)
{
  if (v->visNewCount==v->visNewCap)
  {
    v->visNewCap = (v->visNewCap==0) ? 64 : v->visNewCap*2;
    v->visNew = (uint64_t *) realloc(v->visNew,sizeof(uint64_t)*v->visNewCap);
    if (v->visNew==0) { fprintf(stderr,"starfall: out of memory for a view\n"); abort(); }
  }
  v->visNew[v->visNewCount++] = e;
}

/* HELLO's name : letters , digits , space , _ - . are kept , and if nothing usable is left ( or it is too
 * long ) the server picks one. */
static void pick_name(struct player * p,const struct event * e,uint32_t id)
{
  char clean[128];
  uint32_t n = 0;
  if (e->u8<sizeof(e->text))
  {
    for (uint32_t i=0; i<e->u8; i++)
    {
      unsigned char c = (unsigned char) e->text[i];
      if ( ((c>='a')&&(c<='z')) || ((c>='A')&&(c<='Z')) || ((c>='0')&&(c<='9')) || (c==' ') || (c=='_') || (c=='-') || (c=='.') )
      { clean[n++] = (char) c; }
    }
  }
  uint32_t s = 0;
  while ( (s<n) && (clean[s]==' ') ) { s++; }
  while ( (n>s) && (clean[n-1]==' ') ) { n--; }
  if ( (n==s) || (n-s>NAME_MAX_BYTES) )
  {
    p->nameLen = (uint8_t) snprintf(p->name,sizeof(p->name),"wanderer%u",id % 100000000u);
    return;
  }
  memcpy(p->name,clean+s,n-s);
  p->name[n-s] = 0;
  p->nameLen = (uint8_t) (n-s);
}

/* ------------------------------------------------------------------ joining and leaving */
static void pending_add(struct session * s)
{
  if (pendingCount==pendingCap)
  {
    pendingCap = (pendingCap==0) ? 256 : pendingCap*2;
    pending = (struct session **) realloc(pending,sizeof(struct session *)*pendingCap);
    if (pending==0) { fprintf(stderr,"starfall: out of memory\n"); abort(); }
  }
  pending[pendingCount++] = s;
}

static int pending_remove(struct session * s)
{
  for (uint32_t i=0; i<pendingCount; i++)
  {
    if (pending[i]==s) { pending[i] = pending[--pendingCount]; return 1; }
  }
  return 0;
}

static void add_player(struct session * s,const struct event * e)
{
  uint32_t slot;
  if (freeCount>0) { slot = freeSlots[--freeCount]; }
  else if (maxSlot<MAX_SLOTS) { slot = maxSlot++; }
  else { atomic_store(&s->kill,1); return; }        /* full */

  uint32_t id = nextId++;
  struct player * p = &players[slot];
  memset(p,0,sizeof(*p));
  p->chatIdx = -1;
  pick_name(p,e,id);

  /* Wanderers wake up anywhere in the meadow : spawns are spread over the whole map , which keeps the
   * crowds that do form around the starfall made of players who chose to go there. */
  float x = (float) (250.0 + sm_f64(&rng) * 9500.0);
  float y = (float) (250.0 + sm_f64(&rng) * 9500.0);

  alive[slot]   = 1;
  ids[slot]     = id;
  xs[slot]      = x;
  ys[slot]      = y;
  dxs[slot]     = 0.0f;
  dys[slot]     = 0.0f;
  moveSeq[slot] = 0;
  flags[slot]   = (uint8_t) (id & 7);
  sessOf[slot]  = s;
  s->slot       = (int32_t) slot;

  struct view * v = &views[slot];
  v->visCount = 0;
  v->ev.len = 0;
  v->unrel.len = 0;

  struct buf * b = &v->ev;
  uint32_t a = frame_begin(b,S_WELCOME);
  buf_u32(b,id);
  buf_u32(b,tick);
  buf_f32(b,x);
  buf_f32(b,y);
  buf_str(b,p->name,p->nameLen);
  frame_end(b,a);
  put_hotspot(b);
  if (boardFrame.len) { buf_bytes(b,boardFrame.p,boardFrame.len); }
  online++;
}

static void remove_player(uint32_t slot)
{
  if (players[slot].chatIdx>=0) { chats[players[slot].chatIdx].slot = 0xFFFFFFFFu; }
  alive[slot]  = 0;
  ids[slot]    = 0;
  dxs[slot]    = 0.0f;                    /* the SIMD move runs over every slot : an empty one stands still */
  dys[slot]    = 0.0f;
  sessOf[slot] = 0;
  views[slot].visCount = 0;
  views[slot].ev.len = 0;
  views[slot].unrel.len = 0;
  freeSlots[freeCount++] = slot;
  online--;
}

/* ------------------------------------------------------------------ what players ask for */
static void on_move(uint32_t slot,const struct event * e)
{
  /* the direction normalized in f32 , exactly as docs/CORE.md -> The movement rule */
  float dx = e->dx , dy = e->dy;
  float len = sqrtf(dx*dx + dy*dy);
  if ( (len>1e-6f) && isfinite(len) ) { dx = dx/len; dy = dy/len; }
  else { dx = 0.0f; dy = 0.0f; }
  dxs[slot] = dx;
  dys[slot] = dy;
  moveSeq[slot] = e->seq;
}

/* USE : the wanderer forages the grass with their lantern. What they turn up is rolled from the published
 * table , and the balance is the running total of every find ( nothing ever spends it ). */
static void on_use(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  if ( p->used && (tick-p->lastUse<USE_COOLDOWN) ) { reject(slot,C_USE,R_TOO_SOON); return; }
  p->used = 1;
  p->lastUse = tick;

  uint32_t r = (uint32_t) (sm_next(&rng) % 1000u);
  uint32_t outcome = 0 , acc = 0;
  for (outcome=0; outcome<USE_OUTCOMES-1; outcome++)
  {
    acc += useWeight[outcome];
    if (r<acc) { break; }
  }
  p->balance += useReward[outcome];
  p->foragingUntil = tick+10;
  statUses++;

  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_RESULT);
  buf_u32(b,e->seq);
  buf_u16(b,(uint16_t) outcome);
  buf_u64(b,p->balance);
  frame_end(b,a);

  if (outcome>=4)
  {
    /* a comet pearl or a fallen star : it lights up over your head for everyone around ... */
    p->emote = 7;
    p->emoteUntil = tick+60;
    if (outcome==5) { statMythics++; put_feed(&bcast,FEED_MYTHIC,slot,(uint16_t) outcome); }   /* ... and a fallen star is news */
    else { statLegendaries++; }
  }
}

/* The open map : every cell allows layer 0 and nothing else. */
static void on_layer(uint32_t slot,const struct event * e)
{
  if (e->u8!=0) { reject(slot,C_LAYER,R_LAYER); }
}

static void on_chat(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  if ( (tick<p->chatReady) || (p->chatIdx>=0) || (chatCount>=MAX_CHATS) ) { return; }
  for (uint32_t i=0; i<e->u8; i++)
  {
    unsigned char c = (unsigned char) e->text[i];
    if ( (c<0x20) || (c==0x7f) ) { return; }
  }
  memcpy(chats[chatCount].text,e->text,e->u8);
  chats[chatCount].len  = e->u8;
  chats[chatCount].slot = slot;
  p->chatIdx = (int32_t) chatCount++;
  p->chatReady = tick+40;
}

static void on_emote(uint32_t slot,const struct event * e)
{
  if ( (e->u8>=1) && (e->u8<=6) )
  {
    players[slot].emote = e->u8;
    players[slot].emoteUntil = tick+40;
  }
}

/* ------------------------------------------------------------------ 1. drain */
static struct event * evs = 0;
static uint32_t evCount = 0,evCap = 0;

static void drain(void)
{
  net_drain(&evs,&evCount,&evCap);
  for (uint32_t i=0; i<evCount; i++)
  {
    struct event * e = &evs[i];
    struct session * s = e->s;
    switch (e->type)
    {
      case EV_OPEN :
        s->slot = -1;
        s->pendingSince = tick;
        pending_add(s);
        break;
      case EV_CLOSE :
        if (s->slot>=0) { remove_player((uint32_t) s->slot); }
        else { pending_remove(s); }
        net_free_session(s);
        break;
      case EV_HELLO :
        if (s->slot>=0) { reject((uint32_t) s->slot,C_HELLO,1); }
        else if (pending_remove(s)) { add_player(s,e); }
        break;
      default :
        if (s->slot<0) { atomic_store(&s->kill,1); break; }     /* anything before HELLO breaks the protocol */
        switch (e->type)
        {
          case EV_MOVE  : on_move((uint32_t) s->slot,e);  break;
          case EV_USE   : on_use((uint32_t) s->slot,e);   break;
          case EV_LAYER : on_layer((uint32_t) s->slot,e); break;
          case EV_CHAT  : on_chat((uint32_t) s->slot,e);  break;
          case EV_EMOTE : on_emote((uint32_t) s->slot,e); break;
        }
        break;
    }
  }
  evCount = 0;

  /* connections that never say HELLO are dropped after 5 s */
  if (tick % TICK_HZ==0)
  {
    for (uint32_t i=0; i<pendingCount; i++)
    {
      if (tick-pending[i]->pendingSince>5*TICK_HZ) { atomic_store(&pending[i]->kill,1); }
    }
  }
}

/* ------------------------------------------------------------------ 2. sim */
static void update_board(void)
{
  uint32_t top[BOARD_SIZE];
  uint32_t n = 0;
  for (uint32_t s=0; s<maxSlot; s++)
  {
    if ( (!alive[s]) || (players[s].balance==0) ) { continue; }
    uint64_t b = players[s].balance;
    if ( (n==BOARD_SIZE) && (b<=players[top[n-1]].balance) ) { continue; }
    uint32_t k = (n<BOARD_SIZE) ? n++ : n-1;
    while ( (k>0) && (players[top[k-1]].balance<b) ) { top[k]=top[k-1]; k--; }
    top[k] = s;
  }
  boardFrame.len = 0;
  uint32_t a = frame_begin(&boardFrame,S_BOARD);
  buf_u8(&boardFrame,(uint8_t) n);
  for (uint32_t i=0; i<n; i++)
  {
    buf_u32(&boardFrame,ids[top[i]]);
    buf_u64(&boardFrame,players[top[i]].balance);
    buf_str(&boardFrame,players[top[i]].name,players[top[i]].nameLen);
  }
  frame_end(&boardFrame,a);
  buf_bytes(&bcast,boardFrame.p,boardFrame.len);
}

static void simulate(void)
{
  /* everyone moves at once : x + 5*dx clamped to the world , 16 ( AVX-512 ) or 8 ( AVX2 ) players a step */
  simd_move(xs,ys,dxs,dys,maxSlot);
  for (uint32_t s=0; s<maxSlot; s++)
  {
    if (!alive[s]) { continue; }
    const struct player * p = &players[s];
    uint8_t f = (uint8_t) (ids[s] & 7);
    if (tick<p->foragingUntil) { f |= FLAG_FORAGING; }
    if (tick<p->emoteUntil)    { f |= (uint8_t) ((p->emote & 7) << 4); }
    flags[s] = f;
  }

  if (tick % 100==0) { update_board(); }
}

/* The starfall moves every minute. Before the drain , so a player joining on the very tick it moves is
 * told where it is now , not where it was. */
static void move_starfall(void)
{
  uint64_t k = tick / HOTSPOT_EVERY;
  if (k!=hsK)
  {
    while (hsK<k) { hotspot_advance(); }
    put_hotspot(&bcast);
    put_feed(&bcast,FEED_STARFALL,0xFFFFFFFFu,0);
  }
}

/* ------------------------------------------------------------------ 3. grid */
static void build_grid(void)
{
  memset(cellStart,0,sizeof(cellStart));
  simd_cells(xs,ys,cellOf,maxSlot);
  for (uint32_t s=0; s<maxSlot; s++) { if (alive[s]) { cellStart[cellOf[s]+1]++; } }
  for (uint32_t c=0; c<GRID*GRID; c++) { cellStart[c+1] += cellStart[c]; }
  memcpy(cellFill,cellStart,sizeof(cellFill));
  for (uint32_t s=0; s<maxSlot; s++)
  {
    if (!alive[s]) { continue; }
    uint32_t k = cellFill[cellOf[s]]++;
    gSlot[k] = s;
    gId[k]   = ids[s];
    gX[k]    = xs[s];
    gY[k]    = ys[s];
    uint8_t f = 0;
    if (((tick+ids[s]) % FAR_EVERY)==0) { f |= GF_DUE; }
    if (players[s].chatIdx>=0) { f |= GF_CHAT; }
    gFl[k] = f;
    uint8_t * r = gRec[k];
    wr_u32(r,ids[s]);
    memcpy(r+4,&xs[s],4);
    memcpy(r+8,&ys[s],4);
    r[12] = flags[s];
  }
}

/* ------------------------------------------------------------------ 4. fan-out */
struct wctx
{
  uint64_t * stamp;                     /* per slot : ( generation << 32 | id ) */
  uint32_t gen;
  uint32_t * sends;                     /* grid indices of the records to send */
  uint32_t * enters;                    /* slots that came into view */
  uint32_t * chatFrom;                  /* slots whose chat line this viewer hears */
  uint32_t * candK;                     /* the AOI filter's survivors in one row : grid index ...  */
  float * candD2;                       /* ... and squared distance */
  struct tx * tx;
  uint64_t bytes;
  uint64_t scanNs,packNs;               /* profile : building views , packing them ( sends are in tx ) */
};

static void build_view(uint32_t v,struct wctx * w)
{
  const int64_t tStart = now_ns();
  struct view * view = &views[v];
  w->gen += 2;
  if (w->gen<2) { memset(w->stamp,0,sizeof(uint64_t)*MAX_SLOTS); w->gen = 2; }
  const uint64_t was  = (uint64_t) w->gen << 32;
  const uint64_t kept = (uint64_t) (w->gen+1) << 32;
  for (uint32_t i=0; i<view->visCount; i++)
  {
    uint64_t e = view->vis[i];
    w->stamp[e>>32] = was | (uint32_t) e;
  }
  uint32_t nSends = 0 , nEnters = 0 , nChat = 0;
  view->visNewCount = 0;

  const float vx = xs[v] , vy = ys[v];
  const float R = AOI_KEEP;
  const uint32_t y0 = cell_of(vy-R) , y1 = cell_of(vy+R);
  for (uint32_t gy=y0; gy<=y1; gy++)
  {
    /* the nearest vertical distance from the viewer to this row of cells , and so how wide it is scanned */
    float top = (float) gy * CELL , bot = (float) (gy+1) * CELL;
    float dyRow = (vy<top) ? top-vy : (vy>bot) ? vy-bot : 0.0f;
    if (dyRow>R) { continue; }
    float half = sqrtf(R*R - dyRow*dyRow) + 0.01f;
    uint32_t x0 = cell_of(vx-half) , x1 = cell_of(vx+half);
    uint32_t row = gy*GRID;
    uint32_t a = cellStart[row+x0] , b = cellStart[row+x1+1];
    /* the distance test for the whole row segment in SIMD , then only the survivors one by one */
    uint32_t m = simd_within(gX,gY,a,b,vx,vy,AOI_KEEP*AOI_KEEP,w->candK,w->candD2);
    for (uint32_t i=0; i<m; i++)
    {
      uint32_t k = w->candK[i];
      float d2 = w->candD2[i];
      uint32_t q = gSlot[k];
      if (q==v) { continue; }
      uint32_t id = gId[k];
      int seen = (w->stamp[q]==(was|id));
      if ( (!seen) && (d2>AOI*AOI) ) { continue; }           /* 150 to enter , 155 to stay */
      w->stamp[q] = kept|id;
      vis_push(view,((uint64_t) q<<32)|id);
      uint8_t f = gFl[k];
      if (!seen) { w->enters[nEnters++] = q; w->sends[nSends++] = k; }
      else if ( (d2<=NEAR*NEAR) || (f & GF_DUE) ) { w->sends[nSends++] = k; }
      if ( (f & GF_CHAT) && (d2<=AOI*AOI) ) { w->chatFrom[nChat++] = q; }
    }
  }
  if (players[v].chatIdx>=0) { w->chatFrom[nChat++] = v; }

  struct buf * ev = &view->ev;
  if (bcast.len) { buf_bytes(ev,bcast.p,bcast.len); }

  /* INFO before a player's first record ( reliable , so it is released before this tick's STATE ) */
  for (uint32_t i=0; i<nEnters; i++)
  {
    uint32_t q = w->enters[i];
    uint32_t a = frame_begin(ev,S_INFO);
    buf_u32(ev,ids[q]);
    buf_str(ev,players[q].name,players[q].nameLen);
    frame_end(ev,a);
  }

  /* LEAVE : whoever was in view last tick and is not now */
  uint32_t leaveAt = 0 , nLeave = 0;
  int open = 0;
  for (uint32_t i=0; i<view->visCount; i++)
  {
    uint64_t e = view->vis[i];
    uint32_t id = (uint32_t) e;
    if (w->stamp[e>>32]==(kept|id)) { continue; }
    if ( (!open) || (nLeave==LEAVE_MAX_IDS) )
    {
      if (open) { wr_u16(ev->p+leaveAt+7,(uint16_t) nLeave); frame_end(ev,leaveAt); }
      leaveAt = frame_begin(ev,S_LEAVE);
      buf_u32(ev,tick);
      buf_u16(ev,0);
      nLeave = 0;
      open = 1;
    }
    buf_u32(ev,id);
    nLeave++;
  }
  if (open) { wr_u16(ev->p+leaveAt+7,(uint16_t) nLeave); frame_end(ev,leaveAt); }

  for (uint32_t i=0; i<nChat; i++)
  {
    uint32_t q = w->chatFrom[i];
    const int32_t c = players[q].chatIdx;
    uint32_t a = frame_begin(ev,S_CHAT);
    buf_u32(ev,ids[q]);
    buf_str(ev,chats[c].text,chats[c].len);
    frame_end(ev,a);
  }

  /* STATE : the packer cuts it to fit each datagram ; frames here only have to fit a u16 length */
  struct buf * un = &view->unrel;
  for (uint32_t i=0; i<nSends; )
  {
    uint32_t n = nSends-i;
    if (n>4000) { n=4000; }
    uint32_t a = frame_begin(un,S_STATE);
    buf_u32(un,tick);
    buf_u16(un,(uint16_t) n);
    buf_need(un,n*STATE_RECORD+16);                                /* the 16-byte copies run 3 bytes past */
    simd_copy_records(un->p+un->len,(const uint8_t (*)[16]) gRec,w->sends+i,n);
    un->len += n*STATE_RECORD;
    frame_end(un,a);
    i += n;
  }
  uint32_t a = frame_begin(un,S_TICK_END);
  buf_u32(un,tick);
  buf_u32(un,moveSeq[v]);
  buf_f32(un,vx);
  buf_f32(un,vy);
  buf_u8(un,flags[v]);
  buf_u8(un,0);                                               /* layer : the open map has only layer 0 */
  frame_end(un,a);

  /* this tick's view replaces last tick's */
  uint64_t * t = view->vis; view->vis = view->visNew; view->visNew = t;
  uint32_t c = view->visCap; view->visCap = view->visNewCap; view->visNewCap = c;
  view->visCount = view->visNewCount;

  const int64_t tBuilt = now_ns();
  const uint64_t sent0 = tx_send_ns(w->tx);
  w->bytes += tx_client(w->tx,sessOf[v],ev->p,ev->len,un->p,un->len,tick);
  w->scanNs += (uint64_t) (tBuilt-tStart);
  w->packNs += (uint64_t) (now_ns()-tBuilt) - (tx_send_ns(w->tx)-sent0);   /* sendmmsg is counted on its own */
  ev->len = 0;
  un->len = 0;
}

/* The worker pool. The tick thread hands out viewers in chunks through one atomic counter and works on
 * them itself too ; each worker sends what it built before it reports back , so when the fan-out returns
 * the whole tick is with the kernel. */
#define FAN_CHUNK 32

static struct wctx * wctxs = 0;
static unsigned int nWorkers = 1;
static _Atomic uint32_t jobNext;
static uint32_t jobEnd;
static pthread_mutex_t poolMx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t poolGo = PTHREAD_COND_INITIALIZER;
static pthread_cond_t poolDone = PTHREAD_COND_INITIALIZER;
static uint32_t poolGen = 0,poolBusy = 0;

static void run_jobs(struct wctx * w)
{
  for (;;)
  {
    uint32_t start = atomic_fetch_add_explicit(&jobNext,FAN_CHUNK,memory_order_relaxed);
    if (start>=jobEnd) { break; }
    uint32_t end = start+FAN_CHUNK;
    if (end>jobEnd) { end=jobEnd; }
    for (uint32_t v=start; v<end; v++) { if (alive[v]) { build_view(v,w); } }
  }
  tx_flush(w->tx);
}

static void * worker_main(void * arg)
{
  struct wctx * w = (struct wctx *) arg;
  uint32_t seen = 0;
  for (;;)
  {
    pthread_mutex_lock(&poolMx);
    while (poolGen==seen) { pthread_cond_wait(&poolGo,&poolMx); }
    seen = poolGen;
    pthread_mutex_unlock(&poolMx);

    run_jobs(w);

    pthread_mutex_lock(&poolMx);
    if (--poolBusy==0) { pthread_cond_signal(&poolDone); }
    pthread_mutex_unlock(&poolMx);
  }
  return 0;
}

static uint64_t fanout(void)
{
  atomic_store(&jobNext,0);
  jobEnd = maxSlot;
  for (unsigned int i=0; i<nWorkers; i++) { wctxs[i].bytes = 0; }
  if (nWorkers>1)
  {
    pthread_mutex_lock(&poolMx);
    poolGen++;
    poolBusy = nWorkers-1;
    pthread_cond_broadcast(&poolGo);
    pthread_mutex_unlock(&poolMx);
  }
  run_jobs(&wctxs[0]);
  if (nWorkers>1)
  {
    pthread_mutex_lock(&poolMx);
    while (poolBusy>0) { pthread_cond_wait(&poolDone,&poolMx); }
    pthread_mutex_unlock(&poolMx);
  }
  uint64_t bytes = 0;
  for (unsigned int i=0; i<nWorkers; i++) { bytes += wctxs[i].bytes; }
  return bytes;
}

static void end_tick(void)
{
  for (uint32_t i=0; i<chatCount; i++)
  {
    if (chats[i].slot!=0xFFFFFFFFu) { players[chats[i].slot].chatIdx = -1; }
  }
  chatCount = 0;
  bcast.len = 0;
  tick++;
}

/* ------------------------------------------------------------------ what the HTTP side shows */
static void publish(double avgTick,double worstTick,double avgFan,uint32_t late,double mbps,double bpp)
{
  static struct world_snapshot s;
  memset(&s,0,sizeof(s));
  s.tick = tick;
  s.online = online;
  s.hotspotX = (float) hsX;
  s.hotspotY = (float) hsY;
  s.hotspotR = HOTSPOT_RADIUS;
  s.avgTickMs = avgTick;
  s.worstTickMs = worstTick;
  s.avgFanoutMs = avgFan;
  s.lateTicks = late;
  s.mbOutPerSec = mbps;
  s.bytesPerPlayerPerSec = bpp;
  s.uses = statUses;
  s.mythics = statMythics;
  s.legendaries = statLegendaries;
  const float cellSize = WORLD_SIZE / DENSITY_GRID;
  for (uint32_t i=0; i<maxSlot; i++)
  {
    if (!alive[i]) { continue; }
    int cx = (int) (xs[i]/cellSize) , cy = (int) (ys[i]/cellSize);
    if (cx>=DENSITY_GRID) { cx=DENSITY_GRID-1; }
    if (cy>=DENSITY_GRID) { cy=DENSITY_GRID-1; }
    uint16_t * d = &s.density[cy*DENSITY_GRID+cx];
    if (*d<65535) { (*d)++; }
  }
  /* the leaderboard , read back out of the frame it was sent as */
  if (boardFrame.len>4)
  {
    const uint8_t * p = boardFrame.p+3;
    uint32_t n = *p++;
    for (uint32_t i=0; (i<n) && (i<BOARD_SIZE); i++)
    {
      s.board[i].id = rd_u32(p); p+=4;
      s.board[i].balance = rd_u64(p); p+=8;
      uint32_t len = *p++;
      memcpy(s.board[i].name,p,len); s.board[i].name[len]=0; p+=len;
      s.boardCount++;
    }
  }
  snapshot_publish(&s);
}

/* ------------------------------------------------------------------ the tick loop */
int game_run(uint64_t seed,unsigned int workers)
{
  hotspot_init(seed);
  simd_init();
  rng = seed ^ ((uint64_t) now_ns() * 0xD1B54A32D192ED03ULL);

  if (workers<1) { workers=1; }
  nWorkers = workers;
  wctxs = (struct wctx *) calloc(nWorkers,sizeof(struct wctx));
  if (wctxs==0) { fprintf(stderr,"starfall: out of memory\n"); return 1; }
  for (unsigned int i=0; i<nWorkers; i++)
  {
    struct wctx * w = &wctxs[i];
    w->stamp    = (uint64_t *) calloc(MAX_SLOTS,sizeof(uint64_t));
    w->sends    = (uint32_t *) malloc(sizeof(uint32_t)*MAX_SLOTS);
    w->enters   = (uint32_t *) malloc(sizeof(uint32_t)*MAX_SLOTS);
    w->chatFrom = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+1));
    w->candK    = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+SIMD_SLACK));
    w->candD2   = (float *) malloc(sizeof(float)*(MAX_SLOTS+SIMD_SLACK));
    w->tx       = tx_new();
    if ( (!w->stamp) || (!w->sends) || (!w->enters) || (!w->chatFrom) || (!w->candK) || (!w->candD2) ) { fprintf(stderr,"starfall: out of memory\n"); return 1; }
    if (i>0)
    {
      pthread_t th;
      if (pthread_create(&th,0,worker_main,w)!=0) { fprintf(stderr,"starfall: cannot start fan-out worker %u\n",i); return 1; }
      char name[16];
      snprintf(name,sizeof(name),"fanout-%u",i % 1000u);
      pthread_setname_np(th,name);
      pthread_detach(th);
    }
  }
  update_board();
  bcast.len = 0;

  fprintf(stderr,"starfall: world up , hotspot seed %llu , starfall at %.1f,%.1f , %u fan-out threads , %s batch kernels\n",
          (unsigned long long) seed,hsX,hsY,nWorkers,SIMD_PATH);

  struct timespec next;
  clock_gettime(CLOCK_MONOTONIC,&next);
  int64_t lastReport = now_ns();
  uint64_t lastBytes = 0;
  double sumTick = 0.0 , sumFan = 0.0 , worst = 0.0 , pubWorst = 0.0;
  uint32_t ticksInReport = 0 , late = 0 , lateTotal = 0;
  double lastAvgTick = 0.0 , lastAvgFan = 0.0 , lastMBps = 0.0 , lastBpp = 0.0;

  for (;;)
  {
    int64_t t0 = now_ns();
    atomic_store_explicit(&currentTick,tick,memory_order_relaxed);
    move_starfall();
    drain();
    simulate();
    build_grid();
    int64_t t1 = now_ns();
    fanout();
    int64_t t2 = now_ns();

    double tickMs = (double) (t2-t0) / 1e6;
    sumTick += tickMs;
    sumFan  += (double) (t2-t1) / 1e6;
    if (tickMs>worst) { worst = tickMs; }
    if (tickMs>pubWorst) { pubWorst = tickMs; }
    ticksInReport++;

    if (tick % TICK_HZ==0)
    {
      publish(lastAvgTick,pubWorst,lastAvgFan,lateTotal,lastMBps,lastBpp);
      pubWorst = 0.0;
    }

    int64_t now = now_ns();
    if (now-lastReport>=5000000000LL)
    {
      double secs = (double) (now-lastReport) / 1e9;
      uint64_t bytes = atomic_load(&netStats.bytesOut);
      double mbps = (double) (bytes-lastBytes) / secs / 1e6;
      lastAvgTick = sumTick / ticksInReport;
      lastAvgFan  = sumFan / ticksInReport;
      lastMBps = mbps;
      lastBpp = (online>0) ? (double) (bytes-lastBytes) / secs / online : 0.0;
      /* where the fan-out's CPU time went , summed over the workers , per tick : a sleeping worker costs nothing */
      uint64_t scan = 0 , pack = 0 , send = 0;
      for (unsigned int i=0; i<nWorkers; i++)
      {
        scan += wctxs[i].scanNs; pack += wctxs[i].packNs; send += tx_take_send_ns(wctxs[i].tx);
        wctxs[i].scanNs = wctxs[i].packNs = 0;
      }
      double per = (ticksInReport>0) ? 1e6 * ticksInReport : 1.0;
      fprintf(stderr,"tick %u | online %u | avg tick %.2fms ( fan-out %.2fms : cpu scan %.2f pack %.2f send %.2f ms ) | worst %.2fms | late %u | out %.1f MB/s ( %.0f B/player/s ) | conns +%llu -%llu | slow-kicks %llu | tx-drops %llu\n",
              tick,online,lastAvgTick,lastAvgFan,(double) scan/per,(double) pack/per,(double) send/per,worst,late,mbps,lastBpp,
              (unsigned long long) atomic_load(&netStats.accepted),(unsigned long long) atomic_load(&netStats.closed),
              (unsigned long long) atomic_load(&netStats.slowKicks),(unsigned long long) atomic_load(&netStats.txDrops));
      lastBytes = bytes;
      lastReport = now;
      sumTick = sumFan = worst = 0.0;
      ticksInReport = 0;
      late = 0;
    }

    end_tick();

    /* the next tick is due 50 ms after this one was , not 50 ms from now */
    next.tv_nsec += TICK_NS;
    while (next.tv_nsec>=1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
    struct timespec cur;
    clock_gettime(CLOCK_MONOTONIC,&cur);
    int64_t behind = ((int64_t) cur.tv_sec - next.tv_sec) * 1000000000LL + (cur.tv_nsec - next.tv_nsec);
    if (behind<0)
    {
      while (clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&next,0)==EINTR) { }
    } else
    {
      late++;
      lateTotal++;
      if (behind>1000000000LL) { next = cur; }               /* hopelessly behind : stop trying to catch up */
    }
  }
  return 0;
}
