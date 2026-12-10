/*
 * The world of Out on Parole Online , and the tick loop that runs it.
 *
 * The city is Out on Parole's ( terrain.c , src/citygen.c ). You are out on parole and broke : hustle the
 * streets ( the core USE ) for loose change , wallets , phones , watches , briefcases and , once in a long while ,
 * a bag of cash. What you turn up is your take ( the core balance , never spent ) and the same money goes into
 * your cash , which you spend on a car. Every hustle draws heat , five stars and one more hustle and you are
 * busted ( a quarter of your cash gone ) , heat cools off by itself , faster behind the wheel. Every minute the
 * word goes round about a job somewhere in the city ( the core hotspot ) : hustles there pay triple cash , and
 * draw half as much heat again.
 *
 * One thread owns the world and runs every tick ( 20 Hz ) :
 *   1. drain   every event the receive threads queued ( joins , moves , USEs , layers , buys , chat , leaves )
 *   2. sim     move everyone exactly 5 units on the terrain map , cool the heat , move the job when its minute is up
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

/* ------------------------------------------------------------------ USE ( data/core.json ) : the hustle */
#define USE_OUTCOMES 6
static const uint32_t useWeight[USE_OUTCOMES] = { 600 , 250 , 100 , 40 , 9 , 1 };
static const uint64_t useReward[USE_OUTCOMES] = { 1 , 5 , 25 , 100 , 1000 , 10000 };
/* loose change , a wallet , a phone , a watch , a briefcase , a bag of cash : the heat each one draws */
static const uint32_t useHeat[USE_OUTCOMES]   = { 12 , 16 , 24 , 36 , 80 , 140 };

/* ------------------------------------------------------------------ the heat */
#define HEAT_STAR       100             /* heat per wanted star                                         */
#define HEAT_BUST       600             /* past five stars : busted                                     */
#define HEAT_COOL_FOOT  4               /* on foot , one point of heat cools off every 4 ticks ( 5/s )  */
#define BUST_MARK_TICKS 60
#define SCORE_MARK_TICKS 60
#define JOB_CASH        3               /* hustles inside the job pay triple cash ...                   */
#define JOB_HEAT_NUM    3               /* ... and draw 3/2 the heat                                    */
#define JOB_HEAT_DEN    2

/* ------------------------------------------------------------------ cars ( Out on Parole's own models ) */
/* compact , hatchback , sedan , wagon , pickup , minivan , SUV , off-roader : flags bits 0-2 = model - 1 */
static const uint32_t carPrice[CAR_MODELS+1] = { 0 , 300 , 450 , 700 , 900 , 1200 , 1500 , 2200 , 3500 };

/* ------------------------------------------------------------------ splitmix64 ( docs/CORE.md ) */
static inline uint64_t sm_next(uint64_t * s)
{
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
static inline double sm_f64(uint64_t * s) { return (double) (sm_next(s) >> 11) * (1.0 / 9007199254740992.0); }

/* ------------------------------------------------------------------ the hotspot : the job */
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

/* On the terrain map a draw that lands on a solid building is drawn again , up to 1,000 times , and then the
 * hotspot goes to the nearest open cell ( docs/CORE.md -> The hotspot path ). */
#define HOTSPOT_TRIES 1000

static void hotspot_init(uint64_t seed)
{
  hsRng = seed;
  hsK = 0;
  for (int t=0; t<HOTSPOT_TRIES; t++)
  {
    double u = sm_f64(&hsRng);
    double v = sm_f64(&hsRng);
    hsX = HOTSPOT_MARGIN + ((double) WORLD_SIZE - 2.0*HOTSPOT_MARGIN) * u;
    hsY = HOTSPOT_MARGIN + ((double) WORLD_SIZE - 2.0*HOTSPOT_MARGIN) * v;
    if (terrain_hot_at(hsX,hsY)) { return; }
  }
  terrain_snap_hotspot(&hsX,&hsY);
}

static void hotspot_advance(void)
{
  double x0 = hsX , y0 = hsY;
  hsK++;
  for (int t=0; t<HOTSPOT_TRIES; t++)
  {
    double a = 2.0 * M_PI * sm_f64(&hsRng);
    hsX = reflect(x0 + cos(a)*HOTSPOT_JUMP);
    hsY = reflect(y0 + sin(a)*HOTSPOT_JUMP);
    if (terrain_hot_at(hsX,hsY)) { return; }
  }
  terrain_snap_hotspot(&hsX,&hsY);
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
  uint64_t balance;                     /* USE's own running total , the take ( never spent ) */
  uint32_t cash;                        /* the money a player spends : what hustles paid , less cars and busts */
  uint32_t stash;                       /* cash put away in a lockup : no bust and no knockout touches it */
  uint32_t heat;                        /* 0 .. HEAT_BUST */
  uint32_t lastUse;
  uint32_t hustlingUntil;
  uint32_t bustedUntil;
  uint32_t scoreUntil;
  uint32_t chatReady;
  int32_t chatIdx;                      /* this tick's chat line , or -1 */
  uint32_t hornTick;                    /* the tick of the last horn ( +1 , so 0 is never ) */
  uint32_t runDue;                      /* a run in progress : deliver by this tick ( 0 = none ) */
  uint32_t runPay;
  float runX,runY;
  uint32_t copCalm;                     /* no police dispatched for this player before this tick */
  uint32_t tipReady;                    /* may tip the police off again from this tick */
  uint32_t jackReady;                   /* may jack a car again from this tick */
  uint32_t jackSafe;                    /* nobody can jack this player's car before this tick */
  uint32_t tipBy,tipById,tipUntil;      /* who tipped the police off about this player , and till when it pays */
  uint8_t inShop;                       /* inside a body shop last tick */
  uint8_t chase;                        /* the chase after this player , + 1 ( 0 = none ) */
  uint8_t used;
  uint8_t car;                          /* 0 none , 1 .. CAR_MODELS */
  uint8_t unlocked;                     /* layers this player has unlocked ( a car unlocks layer 1 ) */
  uint8_t nameLen;
  char name[NAME_MAX_BYTES+1];
  /* weapons and health */
  uint8_t hp;
  uint8_t weapon;                       /* in hand */
  uint8_t owned;                        /* bit per weapon ( fists always ) */
  uint8_t mag[WEAPONS],spare[WEAPONS];
  uint8_t shotWeapon,healthWhat;
  uint32_t born;                        /* the tick they got where they are : joined , or woke in hospital */
  uint32_t wakeAt;                      /* knocked out : off to hospital on this tick ( 0 = no ) */
  uint32_t nextShot;                    /* may fire again from this tick */
  uint32_t reloadDone;                  /* reloading till this tick ( 0 = not ) */
  uint32_t lastHurt;
  uint32_t downUntil;                   /* knocked out : can't be hurt , can't shoot */
  uint32_t safeUntil;                   /* just arrived : can't be hurt until they shoot */
  uint32_t healthTick,shotTick;         /* the tick ( +1 ) of the last change of health , and shot */
  uint32_t healthBy;
  float shotX,shotY;                    /* where that shot ended */
};

static uint32_t tick = 0;
static uint32_t maxSlot = 0;            /* every slot ever used is below this */
static uint32_t online = 0;
static uint32_t nextId = 1;
static uint64_t rng;
static uint64_t runRng;                     /* where Dale's runs go : its own stream , so USE rolls are not shifted */
uint32_t gameStartCash = 0;                 /* the cash a new player starts with : START_CASH */
uint32_t raceCountdownSecs = 60;            /* a street race goes this long after it's announced ( RACE_COUNTDOWN ) */
uint32_t vanFirstSecs = 100;                /* the first armoured van is announced this long after the start ( VAN_FIRST ) */
uint32_t vanLoadSecs = 30;                  /* and pulls out this long after it's announced ( VAN_LOAD ) */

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
static struct buf shopsFrame;           /* where the body shops are , for players who join */
static struct buf raceFrame;            /* the street race taking entries or running , for players who join */
static struct buf vanFrame;             /* the armoured van while it's out , for players who join */
static struct buf lockupsFrame;         /* where the lockups are , for players who join */

static uint8_t  layers[MAX_SLOTS+16] __attribute__((aligned(64)));     /* the terrain layer of each slot */

static uint64_t statUses = 0,statMythics = 0,statLegendaries = 0,statBusts = 0,statCars = 0,statRuns = 0;
static uint32_t statDriving = 0;

/* ------------------------------------------------------------------ the grid */
#define GF_FRESH 1                      /* got where they are in the last 4 ticks : joined , or woke in hospital */
#define GF_CHAT 2                       /* said something this tick */
#define GF_HORN 4                       /* sounded the horn this tick */
#define GF_SHOT 8                       /* fired this tick */
#define GF_HEALTH 16                    /* health changed this tick */
#define GF_HURT 32                      /* below full health : said to whoever has them come into view */

static uint32_t cellStart[GRID*GRID+1];
static uint32_t emitK[MAX_SLOTS];      /* grid indices of this tick's GF_CHAT / HORN / SHOT / HEALTH players */
static uint32_t emitN = 0;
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
    p->nameLen = (uint8_t) snprintf(p->name,sizeof(p->name),"parolee%u",id % 100000000u);
    return;
  }
  memcpy(p->name,clean+s,n-s);
  p->name[n-s] = 0;
  p->nameLen = (uint8_t) (n-s);
}

#define SPAWN_SAFE (10*TICK_HZ)
static void put_arms(uint32_t slot,uint8_t why);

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

static void put_wallet(uint32_t slot,uint8_t why)
{
  const struct player * p = &players[slot];
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_WALLET);
  buf_u32(b,p->cash);
  buf_u16(b,(uint16_t) p->heat);
  buf_u8(b,p->car);
  buf_u8(b,why);
  frame_end(b,a);
}

static void put_stash(uint32_t slot,uint32_t moved,uint8_t why)
{
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_STASH);
  buf_u32(b,players[slot].stash);
  buf_u32(b,moved);
  buf_u8(b,why);
  frame_end(b,a);
}

/* Dale ( cars and guns ) takes cash , and what it doesn't cover out of your lockup : he knows where it is.
 * 0 if the two together aren't enough. */
static int spend(uint32_t slot,uint32_t amount)
{
  struct player * p = &players[slot];
  if ( (uint64_t) p->cash + p->stash < amount ) { return 0; }
  if (p->cash>=amount) { p->cash -= amount; return 1; }
  const uint32_t rest = amount-p->cash;
  p->cash = 0;
  p->stash -= rest;
  put_stash(slot,rest,STASH_DALE);
  return 1;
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
  p->cash = gameStartCash;                          /* 0 , unless START_CASH says otherwise ( for trying the cars ) */
  pick_name(p,e,id);
  p->hp = HP_MAX;
  p->owned = 1;
  p->born = tick;
  p->safeUntil = tick+SPAWN_SAFE;

  /* Parolees walk out of a halfway house anywhere in the city , on foot : spawns are spread over the whole map ,
   * which keeps the crowds that do form around the job made of players who chose to go there. Never inside a
   * solid building : a cell that allows layer 0. */
  float x = 5000.0f , y = 5000.0f;
  for (int t=0; t<256; t++)
  {
    x = (float) (250.0 + sm_f64(&rng) * 9500.0);
    y = (float) (250.0 + sm_f64(&rng) * 9500.0);
    if (terrain_allows(cell_of(y)*GRID+cell_of(x),LAYER_FOOT)) { break; }
  }

  alive[slot]   = 1;
  ids[slot]     = id;
  xs[slot]      = x;
  ys[slot]      = y;
  dxs[slot]     = 0.0f;
  dys[slot]     = 0.0f;
  layers[slot]  = LAYER_FOOT;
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
  put_wallet(slot,WALLET_JOIN);
  put_arms(slot,ARMS_JOIN);
  if (shopsFrame.len) { buf_bytes(b,shopsFrame.p,shopsFrame.len); }
  if (raceFrame.len) { buf_bytes(b,raceFrame.p,raceFrame.len); }
  if (vanFrame.len) { buf_bytes(b,vanFrame.p,vanFrame.len); }
  if (lockupsFrame.len) { buf_bytes(b,lockupsFrame.p,lockupsFrame.len); }
  online++;
}

static void remove_player(uint32_t slot)
{
  if (players[slot].chatIdx>=0) { chats[players[slot].chatIdx].slot = 0xFFFFFFFFu; }
  alive[slot]  = 0;
  ids[slot]    = 0;
  dxs[slot]    = 0.0f;                    /* the SIMD move runs over every slot : an empty one stands still */
  dys[slot]    = 0.0f;
  layers[slot] = LAYER_FOOT;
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

/* USE : the hustle. What the parolee turns up is rolled from the published table , and the take ( the core
 * balance ) is the running total of every find , which nothing ever spends. The same money goes into their cash
 * ( triple inside the job ) , and the hustle draws heat : past five stars they are busted. */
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
  p->hustlingUntil = tick+10;
  statUses++;

  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_RESULT);
  buf_u32(b,e->seq);
  buf_u16(b,(uint16_t) outcome);
  buf_u64(b,p->balance);
  frame_end(b,a);

  /* the cash and the heat : the game's own rules , none of it touches the take */
  const double dx = (double) xs[slot] - hsX , dy = (double) ys[slot] - hsY;
  const int inJob = (dx*dx + dy*dy <= (double) HOTSPOT_RADIUS * (double) HOTSPOT_RADIUS);
  uint64_t cash = (uint64_t) p->cash + useReward[outcome] * (inJob ? JOB_CASH : 1);
  p->cash = (cash>0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t) cash;
  uint32_t heat = useHeat[outcome];
  if (inJob) { heat = heat * JOB_HEAT_NUM / JOB_HEAT_DEN; }
  if (layers[slot]==LAYER_CAR) { heat *= 2; }                  /* a car idling at the kerb gets noticed */
  p->heat += heat;

  if (outcome>=4)
  {
    /* a briefcase or a bag of cash : everyone around sees it ... */
    p->scoreUntil = tick+SCORE_MARK_TICKS;
    if (outcome==5) { statMythics++; put_feed(&bcast,FEED_JACKPOT,slot,(uint16_t) outcome); }   /* ... and a bag of cash is news */
    else { statLegendaries++; }
  }

  if (p->heat>=HEAT_BUST)
  {
    p->cash -= p->cash/4;
    p->heat = 0;
    p->bustedUntil = tick+BUST_MARK_TICKS;
    statBusts++;
    put_wallet(slot,WALLET_BUSTED);
  } else
  {
    put_wallet(slot,WALLET_HUSTLE);
  }
}

/* LAYER : on foot ( 0 ) or in a car ( 1 ) anywhere that is not solid , the car only once you own one.
 * The map is checked first ( REJECT 16 ) , then the unlock ( REJECT 17 ). */
static void on_layer(uint32_t slot,const struct event * e)
{
  const unsigned l = e->u8;
  const uint32_t cell = cell_of(ys[slot])*GRID + cell_of(xs[slot]);
  if (!terrain_allows(cell,l)) { reject(slot,C_LAYER,R_LAYER); return; }
  if (!(((terrainFree | players[slot].unlocked) >> l) & 1u)) { reject(slot,C_LAYER,R_LAYER_LOCKED); return; }
  layers[slot] = (uint8_t) l;
}

/* BUY : a car from Dale's lot , delivered wherever you are. Owning one unlocks layer 1 ; buying another swaps it. */
static void on_buy(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  const unsigned car = e->u8;
  if ( (car<1) || (car>CAR_MODELS) ) { reject(slot,C_BUY,BUY_NO_SUCH_CAR); return; }
  if (!spend(slot,carPrice[car])) { reject(slot,C_BUY,BUY_NO_CASH); return; }
  p->car = (uint8_t) car;
  p->unlocked |= (uint8_t) (1u<<LAYER_CAR);
  statCars++;
  put_wallet(slot,WALLET_BUY);
  put_feed(&bcast,FEED_WHEELS,slot,(uint16_t) car);
}

/* HORN : everyone within 150 hears it ( build_view ) ; at most twice a second , and only from a car */
static void on_horn(uint32_t slot)
{
  struct player * p = &players[slot];
  if (layers[slot]!=LAYER_CAR) { return; }
  if ( p->hornTick && (tick+1-p->hornTick<10) ) { return; }
  p->hornTick = tick+1;
}

/* Dale's runs : a package to drop off across the city , against the clock , in a car. The pay is cash ( the
 * take is never touched ) and grows with the distance and with the time left on the clock. */
#define RUN_RADIUS      45.0f
#define RUN_HEAT        40

static void put_run(uint32_t slot,uint8_t state)
{
  const struct player * p = &players[slot];
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_RUN);
  buf_u8(b,state);
  buf_f32(b,p->runX);
  buf_f32(b,p->runY);
  buf_u32(b,p->runDue);
  buf_u32(b,p->runPay);
  frame_end(b,a);
}

static void on_run(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  if (e->u8==0) { if (p->runDue) { p->runDue = 0; put_run(slot,RUN_OFF); } return; }
  if (layers[slot]!=LAYER_CAR) { reject(slot,C_RUN,RUN_NOT_DRIVING); return; }
  if (p->runDue) { put_run(slot,RUN_ON); return; }                /* already on one : say where again */
  /* somewhere 1,200 - 2,800 units off , on a street ( a cell a car can stand on ) */
  float tx = xs[slot] , ty = ys[slot];
  for (int t=0; t<64; t++)
  {
    double d = 1200.0 + 1600.0*sm_f64(&runRng) , a = 6.283185307179586*sm_f64(&runRng);
    double x = xs[slot] + cos(a)*d , y = ys[slot] + sin(a)*d;
    if ( (x<200.0) || (y<200.0) || (x>9800.0) || (y>9800.0) ) { continue; }
    if (!roadCells[cell_of((float) y)*GRID+cell_of((float) x)]) { continue; }
    tx = (float) x; ty = (float) y;
    break;
  }
  const double manhattan = fabs((double) tx-xs[slot]) + fabs((double) ty-ys[slot]);
  if (manhattan<600.0) { reject(slot,C_RUN,RUN_NOT_DRIVING); return; }   /* nowhere to go from here */
  p->runX = tx;
  p->runY = ty;
  p->runDue = tick + (uint32_t) ((manhattan/STEP)*1.35) + 10*TICK_HZ;
  p->runPay = 40 + (uint32_t) (manhattan/15.0);
  put_run(slot,RUN_ON);
}

/* every tick , for a player on a run : there yet ( in a car ) , or out of time */
static void check_run(uint32_t slot)
{
  struct player * p = &players[slot];
  const float dx = xs[slot]-p->runX , dy = ys[slot]-p->runY;
  if ( (layers[slot]==LAYER_CAR) && (dx*dx+dy*dy<=RUN_RADIUS*RUN_RADIUS) )
  {
    const uint32_t left = (p->runDue-tick)/TICK_HZ;
    p->runPay += left*2;                                         /* a bonus for every second to spare */
    uint64_t cash = (uint64_t) p->cash + p->runPay;
    p->cash = (cash>0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t) cash;
    p->heat += RUN_HEAT;
    if (p->heat>=HEAT_BUST) { p->heat = HEAT_BUST-1; }           /* a delivery never gets you busted on its own */
    statRuns++;
    put_run(slot,RUN_DONE);
    put_wallet(slot,WALLET_RUN);
    p->runDue = 0;
  }
  else if ((int32_t) (tick-p->runDue)>=0)
  {
    put_run(slot,RUN_LATE);
    p->runDue = 0;
  }
}


/* ------------------------------------------------------------------ the police
 * Three stars and the city sends patrol cars after you. They are not players ( nothing of the core sees them :
 * no STATE , no visibility , no movement rule ) , only the game's own messages : S_COPS to everyone near one ,
 * S_CHASE to the one they're after. They drive down a cost field from where they last saw you ( Dial's algorithm
 * over the terrain map , asphalt cheaper than kerbs and lawns ) , faster on the street than over a lawn and slower
 * through corners ; they see you within COP_SEE with no building in between ; if none of them has for
 * COP_LOSE_TICKS they give up , and then they leave you be for a while. One within COP_BUST_R : busted. While
 * they're after you , your heat doesn't cool. */
#define TIP_HEAT        150
#define TIP_TICKS       (60*TICK_HZ)
#define TIP_COOLDOWN    (20*TICK_HZ)
#define TIP_RANGE       150.0f
#define TIP_MIN_BOUNTY  25
static void put_tip(uint32_t slot,uint8_t what,uint32_t id,uint32_t amount);
static uint64_t statBounties = 0;
#define COP_STARS       3               /* this many stars and they come , one car , two at 4 , three at 5 */
#define MAX_CHASES      48
#define MAX_COPS        128
#define COP_FIELD       48              /* the field covers 97 x 97 cells around where they last saw you */
#define COP_FW          (2*COP_FIELD+1)
#define COP_SEE         300.0f
#define COP_LOSE_TICKS  (10*TICK_HZ)
#define COP_CALM_TICKS  (15*TICK_HZ)
#define COP_BUST_R      14.0f
#define COP_ROAD_STEP   4.8f            /* 96 units/s on asphalt : a car flat out pulls away , slowly */
#define COP_KERB_STEP   3.0f            /* 60 over kerbs , pavement and lawns : on foot you can lose them */
#define COP_TURN        0.32f           /* radians a tick */
#define COP_VIEW        450.0f          /* players get the police cars this near */
#define COP_LEAVE_TICKS (3*TICK_HZ)

struct chase
{
  uint32_t slot,id;
  float lx,ly;                          /* where they last saw the player , or where they're looking now */
  uint32_t lastSeen,fieldTick,searchTick;
  int ox,oy,fcx,fcy;                    /* the field's corner , and the cell it leads to */
  uint8_t used,cops,seen;
  uint16_t dist[COP_FW*COP_FW];
};
struct cop { float x,y,h; uint32_t chase,leaveTick; uint16_t id; uint8_t state; };
static struct chase chases[MAX_CHASES];
static struct cop cops[MAX_COPS];
static uint16_t nextCopId = 1;
static uint64_t copRng;
static uint64_t statCopBusts = 0 , statChases = 0;
static uint32_t statCops = 0;
/* this tick's police cars , packed once for every view */
static uint32_t copN = 0;
static float copX[MAX_COPS],copY[MAX_COPS];
static uint32_t copAfter[MAX_COPS];     /* the slot it is after , or 0xFFFFFFFF */
static uint8_t copRec[MAX_COPS][12];    /* u16 id , f32 x , f32 y , u8 heading , u8 state */

static inline int walkable(float x,float y) { return terrainCells[cell_of(y)*GRID+cell_of(x)] & 1u; }

/* the cost of getting from every cell around ( lx , ly ) to it : 2 a street cell , 3 any other you can stand on */
static uint16_t dialQ[4][COP_FW*COP_FW*4];
static void chase_field(struct chase * c)
{
  static const int nb[4][2] = { {1,0} , {-1,0} , {0,1} , {0,-1} };
  const int tx = (int) cell_of(c->lx) , ty = (int) cell_of(c->ly);
  c->ox = tx-COP_FIELD; c->oy = ty-COP_FIELD; c->fcx = tx; c->fcy = ty; c->fieldTick = tick;
  memset(c->dist,0xFF,sizeof(c->dist));
  uint32_t qn[4] = { 0 , 0 , 0 , 0 };
  const int t = COP_FIELD*COP_FW+COP_FIELD;
  c->dist[t] = 0;
  dialQ[0][qn[0]++] = (uint16_t) t;
  uint32_t pending = 1;
  for (uint32_t cur=0; pending>0; cur++)
  {
    const uint16_t * q = dialQ[cur&3];
    for (uint32_t i=0; i<qn[cur&3]; i++)
    {
      const int n = q[i];
      pending--;
      if (c->dist[n]!=cur) { continue; }                       /* a stale entry : it was reached cheaper */
      const int lx = n % COP_FW , ly = n / COP_FW;
      for (int k=0; k<4; k++)
      {
        const int mx = lx+nb[k][0] , my = ly+nb[k][1] , gx = c->ox+mx , gy = c->oy+my;
        if ( (mx<0) || (my<0) || (mx>=COP_FW) || (my>=COP_FW) || (gx<0) || (gy<0) || (gx>=GRID) || (gy>=GRID) ) { continue; }
        const uint8_t cell = terrainCells[gy*GRID+gx];
        if (!(cell & 1u)) { continue; }
        const uint32_t d = cur + ( roadCells[gy*GRID+gx] ? 2u : 3u );
        const int m = my*COP_FW+mx;
        if (d<c->dist[m]) { c->dist[m] = (uint16_t) d; dialQ[d&3][qn[d&3]++] = (uint16_t) m; pending++; }
      }
    }
    qn[cur&3] = 0;
  }
}

/* a clear line from the cop to them : no solid cell in between , within COP_SEE */
static int cop_sees(float ax,float ay,float bx,float by)
{
  const float dx = bx-ax , dy = by-ay , d2 = dx*dx+dy*dy;
  if (d2>COP_SEE*COP_SEE) { return 0; }
  const int n = (int) (sqrtf(d2)/10.0f);
  for (int i=1; i<n; i++)
  {
    const float t = (float) i / (float) n;
    if (!walkable(ax+dx*t,ay+dy*t)) { return 0; }
  }
  return 1;
}

static void put_chase(uint32_t slot,uint8_t what,const struct chase * c)
{
  struct buf * b = &views[slot].ev;
  const uint32_t gone = tick-c->lastSeen;
  const uint32_t left = (gone>=COP_LOSE_TICKS) ? 0 : (COP_LOSE_TICKS-gone+TICK_HZ-1)/TICK_HZ;
  uint32_t a = frame_begin(b,S_CHASE);
  buf_u8(b,what);
  buf_u8(b,c->cops);
  buf_u8(b,c->seen);
  buf_u8(b,(uint8_t) left);
  frame_end(b,a);
}

/* the chase is over ( why : CHASE_LOST , CHASE_BUSTED , or 0 to say nothing ) : its cars drive off */
static void chase_end(uint32_t ci,uint8_t why)
{
  struct chase * c = &chases[ci];
  if ( alive[c->slot] && (ids[c->slot]==c->id) )
  {
    struct player * p = &players[c->slot];
    p->chase = 0;
    p->copCalm = tick + COP_CALM_TICKS;
    if ( (why==CHASE_LOST) && (p->heat>=COP_STARS*HEAT_STAR) ) { p->heat = COP_STARS*HEAT_STAR-1; }   /* the heat's off , some */
    if (why) { put_chase(c->slot,why,c); }
  }
  for (uint32_t i=0; i<MAX_COPS; i++)
  {
    if ( (cops[i].state==COP_CHASING) && (cops[i].chase==ci) ) { cops[i].state = COP_LEAVING; cops[i].leaveTick = tick; }
  }
  c->used = 0;
}

/* a car , somewhere 350 - 550 units off on a street , headed for them */
static int cop_spawn(uint32_t ci)
{
  struct chase * c = &chases[ci];
  int k = -1;
  for (int i=0; i<MAX_COPS; i++) { if (cops[i].state==0) { k=i; break; } }
  if (k<0) { return 0; }
  const double px = xs[c->slot] , py = ys[c->slot];
  for (int t=0; t<48; t++)
  {
    const double d = 350.0 + 200.0*sm_f64(&copRng) , a = 2.0*M_PI*sm_f64(&copRng);
    const float x = (float) (px+cos(a)*d) , y = (float) (py+sin(a)*d);
    if ( (x<10.0f) || (y<10.0f) || (x>WORLD_SIZE-10.0f) || (y>WORLD_SIZE-10.0f) ) { continue; }
    if (!roadCells[cell_of(y)*GRID+cell_of(x)]) { continue; }
    struct cop * o = &cops[k];
    o->x = x; o->y = y; o->h = (float) (a>M_PI ? a-M_PI : a+M_PI);
    o->chase = ci; o->leaveTick = 0; o->state = COP_CHASING;
    o->id = nextCopId++;
    if (nextCopId==0) { nextCopId = 1; }
    c->cops++;
    return 1;
  }
  return 0;
}

static uint32_t cops_wanted(const struct player * p)
{
  uint32_t stars = p->heat / HEAT_STAR;
  return (stars>=COP_STARS+2) ? 3 : (stars>=COP_STARS+1) ? 2 : 1;
}

static void cop_bust(uint32_t ci)
{
  const uint32_t slot = chases[ci].slot;
  struct player * p = &players[slot];
  const uint32_t lost = p->cash/4;
  p->cash -= lost;
  p->heat = 0;
  p->bustedUntil = tick+BUST_MARK_TICKS;
  statBusts++;
  statCopBusts++;
  put_wallet(slot,WALLET_COPS);
  /* whoever tipped them off gets half of what the police took ( at least TIP_MIN_BOUNTY ) */
  if ( (tick<p->tipUntil) && alive[p->tipBy] && (ids[p->tipBy]==p->tipById) )
  {
    struct player * t = &players[p->tipBy];
    uint32_t bounty = lost/2;
    if (bounty<TIP_MIN_BOUNTY) { bounty = TIP_MIN_BOUNTY; }
    uint64_t cash = (uint64_t) t->cash + bounty;
    t->cash = (cash>0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t) cash;
    statBounties++;
    put_tip(p->tipBy,TIP_BOUNTY,ids[slot],bounty);
    put_wallet(p->tipBy,WALLET_BOUNTY);
  }
  p->tipUntil = 0;
  if (lost>=250) { put_feed(&bcast,FEED_PICKED_UP,slot,(uint16_t) ((lost>65535u) ? 65535u : lost)); }
  chase_end(ci,CHASE_BUSTED);
}

static int heat_desc(const void * a,const void * b)
{
  const uint64_t x = *(const uint64_t *) a , y = *(const uint64_t *) b;
  return (x<y) ? 1 : (x>y) ? -1 : 0;
}

/* every half second : the hottest players with COP_STARS or more , and nobody after them yet */
static void cops_dispatch(void)
{
  static uint64_t cand[MAX_SLOTS];
  uint32_t freeCh = 0 , n = 0;
  for (uint32_t i=0; i<MAX_CHASES; i++) { freeCh += !chases[i].used; }
  if (freeCh==0) { return; }
  for (uint32_t s=0; s<maxSlot; s++)
  {
    if (!alive[s]) { continue; }
    const struct player * p = &players[s];
    if ( (p->heat<COP_STARS*HEAT_STAR) || p->chase || (tick<p->copCalm) || (tick<p->bustedUntil) ) { continue; }
    cand[n++] = ((uint64_t) p->heat<<32) | s;
  }
  if (n>freeCh) { qsort(cand,n,sizeof(uint64_t),heat_desc); n = freeCh; }
  uint32_t ci = 0;
  for (uint32_t i=0; i<n; i++)
  {
    while (chases[ci].used) { ci++; }
    const uint32_t s = (uint32_t) cand[i];
    struct player * p = &players[s];
    struct chase * c = &chases[ci];
    c->used = 1; c->slot = s; c->id = ids[s];
    c->lx = xs[s]; c->ly = ys[s];                               /* somebody called it in : they know where */
    c->lastSeen = tick; c->searchTick = tick; c->cops = 0; c->seen = 0;
    const uint32_t want = cops_wanted(p);
    for (uint32_t k=0; k<want; k++) { cop_spawn(ci); }
    if (c->cops==0) { c->used = 0; p->copCalm = tick+2*TICK_HZ; continue; }   /* no car free , or no street */
    chase_field(c);
    p->chase = (uint8_t) (ci+1);
    statChases++;
    put_chase(s,CHASE_ON,c);
  }
}

/* steer for ( ax , ay ) : turning takes time , and speed */
static void cop_drive(struct cop * k,float ax,float ay,float scale)
{
  const float want = atan2f(ay-k->y,ax-k->x);
  float d = want-k->h;
  while (d> (float) M_PI) { d -= 2.0f*(float) M_PI; }
  while (d< -(float) M_PI) { d += 2.0f*(float) M_PI; }
  k->h += (d>COP_TURN) ? COP_TURN : (d<-COP_TURN) ? -COP_TURN : d;
  if (k->h> (float) M_PI) { k->h -= 2.0f*(float) M_PI; }
  if (k->h< -(float) M_PI) { k->h += 2.0f*(float) M_PI; }
  const uint8_t here = roadCells[cell_of(k->y)*GRID+cell_of(k->x)];
  float bend = fabsf(d)/1.2f;
  if (bend>1.0f) { bend = 1.0f; }
  float step = ( here ? COP_ROAD_STEP : COP_KERB_STEP ) * scale * (1.0f-0.6f*bend);
  const float dist = sqrtf((ax-k->x)*(ax-k->x)+(ay-k->y)*(ay-k->y));
  if (step>dist) { step = dist; }
  float nx = k->x + cosf(k->h)*step , ny = k->y + sinf(k->h)*step;
  nx = (nx<0.0f) ? 0.0f : (nx>WORLD_SIZE) ? WORLD_SIZE : nx;
  ny = (ny<0.0f) ? 0.0f : (ny>WORLD_SIZE) ? WORLD_SIZE : ny;
  if (walkable(nx,ny))           { k->x = nx; k->y = ny; }
  else if (walkable(nx,k->y))    { k->x = nx; }
  else if (walkable(k->x,ny))    { k->y = ny; }
  else                           { k->h = want; }              /* boxed in : face where it's going */
}

/* two cells down the field from where the cop is , or straight for the target near it ( or off the field ) */
static void cop_aim(const struct chase * c,const struct cop * k,float tx,float ty,float * ax,float * ay)
{
  int cx = (int) cell_of(k->x)-c->ox , cy = (int) cell_of(k->y)-c->oy;
  *ax = tx; *ay = ty;
  if ( (cx<0) || (cy<0) || (cx>=COP_FW) || (cy>=COP_FW) ) { return; }
  uint16_t here = c->dist[cy*COP_FW+cx];
  if ( (here==0xFFFF) || (here<=4) ) { return; }
  for (int s=0; s<2; s++)
  {
    int bx = cx , by = cy;
    uint16_t best = here;
    if ( (cx+1<COP_FW) && (c->dist[cy*COP_FW+cx+1]<best) ) { best = c->dist[cy*COP_FW+cx+1]; bx = cx+1; by = cy; }
    if ( (cx>0)        && (c->dist[cy*COP_FW+cx-1]<best) ) { best = c->dist[cy*COP_FW+cx-1]; bx = cx-1; by = cy; }
    if ( (cy+1<COP_FW) && (c->dist[(cy+1)*COP_FW+cx]<best) ) { best = c->dist[(cy+1)*COP_FW+cx]; bx = cx; by = cy+1; }
    if ( (cy>0)        && (c->dist[(cy-1)*COP_FW+cx]<best) ) { best = c->dist[(cy-1)*COP_FW+cx]; bx = cx; by = cy-1; }
    if (best==here) { break; }
    cx = bx; cy = by; here = best;
  }
  *ax = ((float) (c->ox+cx) + 0.5f) * CELL;
  *ay = ((float) (c->oy+cy) + 0.5f) * CELL;
}

static void cops_tick(void)
{
  if (tick%10==0) { cops_dispatch(); }
  for (uint32_t ci=0; ci<MAX_CHASES; ci++)
  {
    struct chase * c = &chases[ci];
    if (!c->used) { continue; }
    if ( (!alive[c->slot]) || (ids[c->slot]!=c->id) || (tick<players[c->slot].bustedUntil) ) { chase_end(ci,0); continue; }
    const float px = xs[c->slot] , py = ys[c->slot];
    c->seen = 0;
    for (uint32_t i=0; i<MAX_COPS; i++)
    {
      const struct cop * k = &cops[i];
      if ( (k->state==COP_CHASING) && (k->chase==ci) && cop_sees(k->x,k->y,px,py) ) { c->seen = 1; break; }
    }
    if (c->seen) { c->lastSeen = tick; c->lx = px; c->ly = py; }
    else if (tick-c->lastSeen>=COP_LOSE_TICKS) { chase_end(ci,CHASE_LOST); continue; }
    if ( (tick%10==5) && (c->cops<cops_wanted(&players[c->slot])) ) { cop_spawn(ci); }      /* more stars , more cars */
    const int moved = abs((int) cell_of(c->lx)-c->fcx) + abs((int) cell_of(c->ly)-c->fcy);
    if ( ((moved>1) && (tick-c->fieldTick>=4)) || ((moved>0) && (tick-c->fieldTick>=20)) ) { chase_field(c); }
    if (tick%10==0) { put_chase(c->slot,CHASE_ON,c); }
  }

  for (uint32_t i=0; i<MAX_COPS; i++)
  {
    struct cop * k = &cops[i];
    if (k->state==COP_LEAVING)
    {
      if (tick-k->leaveTick>=COP_LEAVE_TICKS) { k->state = 0; continue; }
      cop_drive(k,k->x+cosf(k->h)*60.0f,k->y+sinf(k->h)*60.0f,0.7f);
      continue;
    }
    if (k->state!=COP_CHASING) { continue; }
    struct chase * c = &chases[k->chase];
    const float px = xs[c->slot] , py = ys[c->slot];
    if (c->seen)
    {
      const float dx = px-k->x , dy = py-k->y;
      if (dx*dx+dy*dy<=COP_BUST_R*COP_BUST_R) { cop_bust(k->chase); continue; }
    } else
    {
      /* where they lost you , and still no sign : somewhere near to look next */
      const float dx = c->lx-k->x , dy = c->ly-k->y;
      if ( (dx*dx+dy*dy<40.0f*40.0f) && (tick-c->searchTick>=2*TICK_HZ) )
      {
        for (int t=0; t<16; t++)
        {
          const float sx = c->lx + (float) ((sm_f64(&copRng)-0.5)*300.0) , sy = c->ly + (float) ((sm_f64(&copRng)-0.5)*300.0);
          if ( (sx>0.0f) && (sy>0.0f) && (sx<WORLD_SIZE) && (sy<WORLD_SIZE) && walkable(sx,sy) ) { c->lx = sx; c->ly = sy; break; }
        }
        c->searchTick = tick;
      }
    }
    float ax , ay;
    cop_aim(c,k,c->seen ? px : c->lx,c->seen ? py : c->ly,&ax,&ay);
    cop_drive(k,ax,ay,1.0f);
  }

  copN = 0;
  for (uint32_t i=0; i<MAX_COPS; i++)
  {
    const struct cop * k = &cops[i];
    if (!k->state) { continue; }
    copX[copN] = k->x;
    copY[copN] = k->y;
    copAfter[copN] = (k->state==COP_CHASING) ? chases[k->chase].slot : 0xFFFFFFFFu;
    uint8_t * r = copRec[copN];
    r[0] = (uint8_t) (k->id & 0xFF); r[1] = (uint8_t) (k->id >> 8);
    memcpy(r+2,&k->x,4);
    memcpy(r+6,&k->y,4);
    float h = k->h; if (h<0.0f) { h += 2.0f*(float) M_PI; }
    r[10] = (uint8_t) ((int) (h*(256.0f/(2.0f*(float) M_PI))) & 0xFF);
    r[11] = k->state;
    copN++;
  }
  statCops = copN;
}

/* ------------------------------------------------------------------ Clean Slate : body shops
 * A spray booth over a few side streets , found on the terrain map itself at start ( the nearest straight stretch
 * of two-cell street to each of eight points round the city ) and sent to every player on join. Drive through one
 * with heat on you and it's gone , for SHOP_STAR_PRICE a star , and any chase with it , unless a police car can
 * see you pull in. */
#define MAX_SHOPS       8
#define SHOP_STAR_PRICE 50
static float shopX0[MAX_SHOPS],shopY0[MAX_SHOPS],shopX1[MAX_SHOPS],shopY1[MAX_SHOPS];
static uint32_t nShops = 0;
static uint64_t statSprays = 0 , statTips = 0;

static int car_cell(int c,int r)
{
  return (c>=0) && (r>=0) && (c<GRID) && (r<GRID) && roadCells[r*GRID+c];
}
/* ( c , r ) starts a straight two-cell street , 7 cells long , with no asphalt either side */
static int shop_fits(int c,int r,int vert)
{
  for (int k=-3; k<=3; k++)
  {
    if (vert) { if ( (!car_cell(c,r+k)) || (!car_cell(c+1,r+k)) || car_cell(c-1,r+k) || car_cell(c+2,r+k) ) { return 0; } }
    else      { if ( (!car_cell(c+k,r)) || (!car_cell(c+k,r+1)) || car_cell(c+k,r-1) || car_cell(c+k,r+2) ) { return 0; } }
  }
  return 1;
}
static void shops_init(void)
{
  static const float anchor[MAX_SHOPS][2] = { {1800,1800},{5000,1400},{8200,1800},{1400,5000},{8600,5000},{1800,8200},{5000,8600},{8200,8200} };
  for (int a=0; a<MAX_SHOPS; a++)
  {
    const int ac = (int) (anchor[a][0]/CELL) , ar = (int) (anchor[a][1]/CELL);
    int found = 0;
    for (int rr=0; (rr<80) && (!found); rr++)
    {
      for (int dr=-rr; (dr<=rr) && (!found); dr++)
      {
        for (int dc=-rr; (dc<=rr) && (!found); dc++)
        {
          if ( (abs(dc)!=rr) && (abs(dr)!=rr) ) { continue; }     /* the ring at rr only */
          const int c = ac+dc , r = ar+dr;
          for (int vert=1; (vert>=0) && (!found); vert--)
          {
            if (!shop_fits(c,r,vert)) { continue; }
            shopX0[nShops] = (float) c*CELL;
            shopY0[nShops] = (float) r*CELL;
            shopX1[nShops] = (float) (c+(vert ? 2 : 1))*CELL;
            shopY1[nShops] = (float) (r+(vert ? 1 : 2))*CELL;
            nShops++;
            found = 1;
          }
        }
      }
    }
  }
  uint32_t at = frame_begin(&shopsFrame,S_SHOPS);
  buf_u8(&shopsFrame,(uint8_t) nShops);
  for (uint32_t i=0; i<nShops; i++)
  {
    buf_f32(&shopsFrame,shopX0[i]); buf_f32(&shopsFrame,shopY0[i]); buf_f32(&shopsFrame,shopX1[i]); buf_f32(&shopsFrame,shopY1[i]);
    buf_u8(&shopsFrame,(uint8_t) ((shopY1[i]-shopY0[i])<(shopX1[i]-shopX0[i])));
  }
  frame_end(&shopsFrame,at);
  fprintf(stderr,"starfall: %u body shops\n",nShops);
}

static void put_shop(uint32_t slot,uint8_t result,uint32_t cost)
{
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_SHOP);
  buf_u8(b,result);
  buf_u32(b,cost);
  frame_end(b,a);
}

/* every tick , for a driver : pulled into a body shop ? ( once each time in ) */
static void shop_check(uint32_t slot)
{
  struct player * p = &players[slot];
  const float x = xs[slot] , y = ys[slot];
  int in = 0;
  for (uint32_t i=0; i<nShops; i++) { if ( (x>=shopX0[i]) && (x<shopX1[i]) && (y>=shopY0[i]) && (y<shopY1[i]) ) { in = 1; break; } }
  if (!in) { p->inShop = 0; return; }
  if (p->inShop) { return; }
  p->inShop = 1;
  if (p->heat==0) { put_shop(slot,SHOP_CLEAN,0); return; }
  const uint32_t stars = p->heat/HEAT_STAR , cost = SHOP_STAR_PRICE * (stars>0 ? stars : 1);
  if ( p->chase && chases[p->chase-1].seen ) { put_shop(slot,SHOP_WATCHED,cost); return; }
  if (p->cash<cost) { put_shop(slot,SHOP_BROKE,cost); return; }
  p->cash -= cost;
  p->heat = 0;
  p->tipUntil = 0;
  if (p->chase) { chase_end(p->chase-1,0); }
  statSprays++;
  put_shop(slot,SHOP_DONE,cost);
  put_wallet(slot,WALLET_SPRAY);
}

/* ------------------------------------------------------------------ tip-offs
 * Tell the police about somebody near you with a star or more : it puts TIP_HEAT on them ( and if the police are
 * already after them , tells them where they are ) , and if the police pick them up within TIP_TICKS you get half
 * of what was taken off them. They hear who it was. */
static void put_tip(uint32_t slot,uint8_t what,uint32_t id,uint32_t amount)
{
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_TIP);
  buf_u8(b,what);
  buf_u32(b,id);
  buf_u32(b,amount);
  frame_end(b,a);
}

static void on_tip(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  if (tick<p->tipReady) { reject(slot,C_TIP,TIP_TOO_SOON); return; }
  uint32_t q = 0xFFFFFFFFu;
  for (uint32_t i=0; i<maxSlot; i++) { if (alive[i] && (ids[i]==e->seq)) { q = i; break; } }
  if (q==0xFFFFFFFFu) { reject(slot,C_TIP,TIP_NOT_HERE); return; }
  const float dx = xs[q]-xs[slot] , dy = ys[q]-ys[slot];
  if ( (q==slot) || (dx*dx+dy*dy>TIP_RANGE*TIP_RANGE) ) { reject(slot,C_TIP,TIP_NOT_HERE); return; }
  struct player * t = &players[q];
  if (t->heat<HEAT_STAR) { reject(slot,C_TIP,TIP_CLEAN); return; }
  p->tipReady = tick+TIP_COOLDOWN;
  t->heat += TIP_HEAT;
  if (t->heat>=HEAT_BUST) { t->heat = HEAT_BUST-1; }               /* a tip-off alone never busts anyone */
  t->tipBy = slot; t->tipById = ids[slot]; t->tipUntil = tick+TIP_TICKS;
  if (t->chase) { struct chase * c = &chases[t->chase-1]; c->lx = xs[q]; c->ly = ys[q]; c->lastSeen = tick; }
  else { t->copCalm = 0; }                                          /* and a call cuts any quiet spell short */
  statTips++;
  put_tip(q,TIP_SNITCHED,ids[slot],0);
  put_wallet(q,WALLET_TIPPED);
  put_tip(slot,TIP_TAKEN,ids[q],0);
}

/* ------------------------------------------------------------------ street races
 * A race meet every couple of minutes. The server picks a start line on a wide street and a route over the city :
 * four checkpoints and a finish , each leg 500 - 900 units on , and tells everyone ( S_RACE ). For a minute drivers
 * can pull up at the start line and pay RACE_FEE to enter ( C_RACE 1 ). Then it's go : through the checkpoints in
 * order , in the car , by any streets you like , before the clock runs out ( the route flat out along the streets ,
 * half again , and 15 s ). The fees and RACE_PURSE go to the first three over the line , 60 / 30 / 10 ( 70 / 30 with
 * two finishers , all of it with one ). Getting out of the car is out of the race. A racer is a player like any
 * other : the core rule moves them , the race only watches where they are. */
#define RACE_POINTS     6               /* the start line , four checkpoints , the finish */
#define RACE_MAX        16              /* racers in one race */
#define RACE_FEE        50
#define RACE_PURSE      100
#define RACE_START_R    80.0f           /* how near the start line you have to be to enter , and at the start */
#define RACE_CP_R       45.0f           /* how near a checkpoint counts as through it */
#define RACE_FIRST      (40*TICK_HZ)    /* the first meet is announced this long after the server starts */
#define RACE_GAP        (75*TICK_HZ)    /* and the next one this long after the last is over */
#define RACE_SHOWN      8               /* results sent */

enum { RACER_IN = 0 , RACER_OUT , RACER_DONE };
struct racer { uint32_t slot , id , next , doneTick , paid; uint8_t state , place; };
static struct racer racers[RACE_MAX];
static uint32_t nRacers = 0 , raceState = 0 , raceNo = 0 , raceStartTick = 0 , raceEndTick = 0 , raceNextAt = RACE_FIRST;
static uint32_t raceFinishers = 0 , raceDirty = 0;
static float raceX[RACE_POINTS] , raceY[RACE_POINTS];
static uint64_t raceRng , statRaces = 0 , statRacers = 0;
static uint16_t * raceDist = 0;         /* breadth-first scratch over the cells , 0xFFFF = not reached */
static uint32_t * raceQueue = 0;

/* A cell in the middle of asphalt three cells wide or more : an avenue , a street , or a crossing. */
static int wide_street(int c,int r)
{
  for (int dr=-1; dr<=1; dr++) { for (int dc=-1; dc<=1; dc++) { if (!car_cell(c+dc,r+dr)) { return 0; } } }
  return 1;
}

/* The nearest wide-street cell to ( x , y ) , searched in rings , or 0 if there's none within 30 cells. */
static int race_snap(double x,double y,int * oc,int * orow)
{
  const int ac = (int) (x/CELL) , ar = (int) (y/CELL);
  for (int rr=0; rr<30; rr++)
  {
    for (int dr=-rr; dr<=rr; dr++)
    {
      for (int dc=-rr; dc<=rr; dc++)
      {
        if ( (abs(dc)!=rr) && (abs(dr)!=rr) ) { continue; }
        if (wide_street(ac+dc,ar+dr)) { *oc = ac+dc; *orow = ar+dr; return 1; }
      }
    }
  }
  return 0;
}

/* Cells along the streets from one cell to another ( a car's four-way steps ) , or 0 if it can't be driven. */
static uint32_t street_cells(int c0,int r0,int c1,int r1)
{
  if ( (raceDist==0) || (raceQueue==0) ) { return 0; }
  memset(raceDist,0xFF,sizeof(uint16_t)*GRID*GRID);
  uint32_t head = 0 , tail = 0;
  raceDist[r0*GRID+c0] = 0;
  raceQueue[tail++] = (uint32_t) (r0*GRID+c0);
  const uint32_t goal = (uint32_t) (r1*GRID+c1);
  while (head<tail)
  {
    const uint32_t at = raceQueue[head++];
    if (at==goal) { return raceDist[at]; }
    const int c = (int) (at % GRID) , r = (int) (at / GRID);
    static const int dc[4] = { 1 , -1 , 0 , 0 } , dr[4] = { 0 , 0 , 1 , -1 };
    for (int k=0; k<4; k++)
    {
      const int nc = c+dc[k] , nr = r+dr[k];
      if (!car_cell(nc,nr)) { continue; }
      const uint32_t n = (uint32_t) (nr*GRID+nc);
      if (raceDist[n]!=0xFFFF) { continue; }
      raceDist[n] = (uint16_t) (raceDist[at]+1);
      raceQueue[tail++] = n;
    }
  }
  return 0;
}

/* A route : the start line somewhere , then each point 500 - 900 units on from the last , not back near an earlier
 * one , and not much more winding to drive than it is far. Returns the cells along the streets , or 0. */
static uint32_t race_route(void)
{
  for (int attempt=0; attempt<16; attempt++)
  {
    int c,r;
    if (!race_snap(800.0+8400.0*sm_f64(&raceRng),800.0+8400.0*sm_f64(&raceRng),&c,&r)) { continue; }
    raceX[0] = ((float) c+0.5f)*CELL;
    raceY[0] = ((float) r+0.5f)*CELL;
    uint32_t total = 0;
    int k = 1;
    for (; k<RACE_POINTS; k++)
    {
      int ok = 0;
      for (int t=0; (t<48) && (!ok); t++)
      {
        const double d = 500.0+400.0*sm_f64(&raceRng) , a = 6.283185307179586*sm_f64(&raceRng);
        const double x = raceX[k-1]+cos(a)*d , y = raceY[k-1]+sin(a)*d;
        if ( (x<300.0) || (y<300.0) || (x>9700.0) || (y>9700.0) ) { continue; }
        int nc,nr;
        if (!race_snap(x,y,&nc,&nr)) { continue; }
        const float px = ((float) nc+0.5f)*CELL , py = ((float) nr+0.5f)*CELL;
        int near = 0;
        for (int j=0; j<k; j++) { const float ex = px-raceX[j] , ey = py-raceY[j]; if (ex*ex+ey*ey<400.0f*400.0f) { near = 1; } }
        if (near) { continue; }
        const int pc = (int) (raceX[k-1]/CELL) , pr = (int) (raceY[k-1]/CELL);
        const uint32_t cells = street_cells(pc,pr,nc,nr);
        const double straight = hypot((double) px-raceX[k-1],(double) py-raceY[k-1]);
        if ( (cells==0) || ((double) cells*CELL>2.0*straight) ) { continue; }
        raceX[k] = px;
        raceY[k] = py;
        total += cells;
        ok = 1;
      }
      if (!ok) { break; }
    }
    if (k==RACE_POINTS) { return total; }
  }
  return 0;
}

static void put_racer(uint32_t slot,uint8_t what,const struct racer * q,uint32_t amount)
{
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_RACER);
  buf_u8(b,what);
  buf_u8(b,(uint8_t) (q ? q->next : 0));
  buf_u8(b,(uint8_t) (q ? q->place : 0));
  buf_u32(b,( (q!=0) && (raceState>=RACE_ON) ) ? ( (q->state==RACER_DONE) ? q->doneTick : tick ) - raceStartTick : 0);
  buf_u32(b,amount);
  frame_end(b,a);
}

static int racer_order(const void * a,const void * b)
{
  const struct racer * x = (const struct racer *) a , * y = (const struct racer *) b;
  if (x->state!=y->state) { return (x->state==RACER_DONE) ? -1 : (y->state==RACER_DONE) ? 1 : 0; }
  return (x->place<y->place) ? -1 : (x->place>y->place);
}

/* S_RACE into raceFrame ( kept for players who join while it's on ) and out to everyone. */
static void race_broadcast(void)
{
  raceFrame.len = 0;
  struct buf * b = &raceFrame;
  uint32_t a = frame_begin(b,S_RACE);
  buf_u8(b,(uint8_t) raceState);
  buf_u32(b,raceNo);
  buf_u32(b,raceStartTick);
  buf_u32(b,raceEndTick);
  buf_u16(b,RACE_FEE);
  buf_u16(b,RACE_PURSE);
  buf_u8(b,(uint8_t) nRacers);
  buf_u8(b,RACE_POINTS);
  for (int k=0; k<RACE_POINTS; k++) { buf_f32(b,raceX[k]); buf_f32(b,raceY[k]); }
  uint32_t shown = 0;
  if (raceState==RACE_OVER) { for (uint32_t i=0; i<nRacers; i++) { shown += (racers[i].state==RACER_DONE); } }
  if (shown>RACE_SHOWN) { shown = RACE_SHOWN; }
  buf_u8(b,(uint8_t) shown);
  for (uint32_t i=0; i<shown; i++)             /* racers is in finishing order once it's over */
  {
    const struct racer * q = &racers[i];
    const struct player * p = &players[q->slot];
    const int here = alive[q->slot] && (ids[q->slot]==q->id);
    buf_u32(b,q->id);
    buf_u32(b,q->doneTick-raceStartTick);
    buf_u32(b,q->paid);
    if (here) { buf_str(b,p->name,p->nameLen); } else { buf_str(b,"",0); }
  }
  frame_end(b,a);
  buf_bytes(&bcast,raceFrame.p,raceFrame.len);
  raceDirty = 0;
}

static void race_announce(void)
{
  const uint32_t cells = race_route();
  if (cells==0) { raceNextAt = tick+RACE_GAP; return; }      /* no route this time : try again later */
  const uint32_t par = (uint32_t) ((double) cells*CELL/STEP);
  raceNo++;
  nRacers = 0;
  raceFinishers = 0;
  raceState = RACE_OPEN;
  raceStartTick = tick+raceCountdownSecs*TICK_HZ;
  raceEndTick = raceStartTick + par + par/2 + 15*TICK_HZ;
  race_broadcast();
}

static int racer_here(const struct racer * q) { return alive[q->slot] && (ids[q->slot]==q->id); }

static int at_start_line(uint32_t slot,float r)
{
  const float dx = xs[slot]-raceX[0] , dy = ys[slot]-raceY[0];
  return (layers[slot]==LAYER_CAR) && (dx*dx+dy*dy<=r*r);
}

static void give_cash(uint32_t slot,uint32_t amount)
{
  uint64_t cash = (uint64_t) players[slot].cash + amount;
  players[slot].cash = (cash>0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t) cash;
}

static void on_race(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  int mine = -1;
  for (uint32_t i=0; i<nRacers; i++) { if ( (racers[i].slot==slot) && (racers[i].id==ids[slot]) ) { mine = (int) i; } }
  if (e->u8==0)
  {
    if ( (raceState!=RACE_OPEN) || (mine<0) ) { return; }
    racers[mine] = racers[--nRacers];
    give_cash(slot,RACE_FEE);
    put_wallet(slot,WALLET_RACE);
    put_racer(slot,RACER_WITHDRAWN,0,RACE_FEE);
    raceDirty = 1;
    return;
  }
  if (raceState!=RACE_OPEN) { reject(slot,C_RACE,RACE_CLOSED); return; }
  if (mine>=0) { put_racer(slot,RACER_ENTERED,&racers[mine],RACE_FEE); return; }   /* already in : say so again */
  if (!at_start_line(slot,RACE_START_R)) { reject(slot,C_RACE,RACE_NOT_HERE); return; }
  if (p->cash<RACE_FEE) { reject(slot,C_RACE,RACE_BROKE); return; }
  if (nRacers==RACE_MAX) { reject(slot,C_RACE,RACE_FULL); return; }
  p->cash -= RACE_FEE;
  struct racer * q = &racers[nRacers++];
  memset(q,0,sizeof(*q));
  q->slot = slot;
  q->id = ids[slot];
  q->next = 1;
  q->state = RACER_IN;
  put_wallet(slot,WALLET_RACE);
  put_racer(slot,RACER_ENTERED,q,RACE_FEE);
  raceDirty = 1;
}

static void race_over(void)
{
  raceState = RACE_OVER;
  /* the pot : every fee that went to the start , and the purse , to the first three over the line */
  uint32_t pot = RACE_PURSE , started = 0;
  for (uint32_t i=0; i<nRacers; i++) { pot += RACE_FEE; started++; }
  qsort(racers,nRacers,sizeof(struct racer),racer_order);
  static const uint32_t share1[1] = { 100 } , share2[2] = { 70 , 30 } , share3[3] = { 60 , 30 , 10 };
  const uint32_t * share = (raceFinishers>=3) ? share3 : (raceFinishers==2) ? share2 : share1;
  for (uint32_t i=0; (i<raceFinishers) && (i<3); i++)
  {
    struct racer * q = &racers[i];
    q->paid = pot*share[i]/100;
    if (!racer_here(q)) { continue; }                          /* finished , then left : the prize goes with them */
    give_cash(q->slot,q->paid);
    put_wallet(q->slot,WALLET_PRIZE);
    put_racer(q->slot,RACER_PRIZE,q,q->paid);
  }
  if (started>0) { statRaces++; statRacers += started; }
  race_broadcast();
  raceFrame.len = 0;                                           /* over : nothing for players who join now */
  raceState = 0;
  nRacers = 0;
  raceNextAt = tick+RACE_GAP;
}

/* every tick : announce , start , watch the racers through their checkpoints , finish */
static void race_tick(void)
{
  if (raceState==0) { if ((int32_t) (tick-raceNextAt)>=0) { race_announce(); } return; }

  if (raceState==RACE_OPEN)
  {
    for (uint32_t i=0; i<nRacers; )                            /* gone : no refund for leaving the server */
    {
      if (!racer_here(&racers[i])) { racers[i] = racers[--nRacers]; raceDirty = 1; } else { i++; }
    }
    if ((int32_t) (tick-raceStartTick)<0)
    {
      if ( raceDirty && (tick % TICK_HZ==0) ) { race_broadcast(); }
      return;
    }
    /* go : whoever's at the start line in a car races , anybody else gets the fee back */
    for (uint32_t i=0; i<nRacers; )
    {
      struct racer * q = &racers[i];
      if (at_start_line(q->slot,RACE_START_R*1.5f)) { i++; continue; }
      give_cash(q->slot,RACE_FEE);
      put_wallet(q->slot,WALLET_RACE);
      put_racer(q->slot,RACER_SCRATCHED,0,RACE_FEE);
      racers[i] = racers[--nRacers];
    }
    if (nRacers==0) { race_over(); return; }
    raceState = RACE_ON;
    for (uint32_t i=0; i<nRacers; i++) { put_racer(racers[i].slot,RACER_GO,&racers[i],0); }
    race_broadcast();
    return;
  }

  /* RACE_ON */
  uint32_t still = 0;
  const int late = (int32_t) (tick-raceEndTick)>=0;
  for (uint32_t i=0; i<nRacers; i++)
  {
    struct racer * q = &racers[i];
    if (q->state!=RACER_IN) { continue; }
    if (!racer_here(q)) { q->state = RACER_OUT; continue; }
    if ( (layers[q->slot]!=LAYER_CAR) || late ) { q->state = RACER_OUT; put_racer(q->slot,RACER_DNF,q,0); continue; }
    const float dx = xs[q->slot]-raceX[q->next] , dy = ys[q->slot]-raceY[q->next];
    if (dx*dx+dy*dy<=RACE_CP_R*RACE_CP_R)
    {
      q->next++;
      if (q->next==RACE_POINTS)
      {
        q->state = RACER_DONE;
        q->doneTick = tick;
        q->place = (uint8_t) (++raceFinishers);
        put_racer(q->slot,RACER_FINISHED,q,0);
        continue;
      }
      put_racer(q->slot,RACER_CHECKPOINT,q,0);
    }
    still++;
  }
  if (still==0) { race_over(); }
}

/* ------------------------------------------------------------------ weapons , health and ammunition
 * Weapons are bought once , for cash , with one magazine in them. Ammunition is never sold : it comes out of the
 * few crates lying round the city , and off whoever you knock out. Like the police , all of it is the game's own :
 * nothing here moves anybody , stops anybody or touches the take. A knockout costs a quarter of your cash and half
 * your spare rounds , and then you're protected for a few seconds where you stand. No weapon reaches further than
 * the 150 units a player can see. Every shot draws heat. Nothing is shot from a car , and a car takes half of
 * whatever hits it. */
struct weapon
{
  uint32_t price;
  uint8_t damage , pellets , interval , mag , reload , crate;   /* interval and reload in ticks ; crate : rounds in one */
  float range , spread , zoomSpread;                           /* spread : the half angle of the cone , radians */
};
static const struct weapon weapons[WEAPONS] =
{ /* price  dmg pel int mag rel crate  range  spread  zoomed */
  {     0 ,  8 , 1 ,  8 ,  0 ,  0 ,  0 ,  16.0f , 0.00f , 0.000f },     /* fists    */
  {   150 , 20 , 1 ,  6 ,  8 , 24 ,  8 , 100.0f , 0.05f , 0.020f },     /* pistol   : cheap , steady          */
  {   500 ,  9 , 1 ,  2 , 24 , 40 , 16 ,  80.0f , 0.14f , 0.090f },     /* SMG      : automatic , sprays      */
  {   650 ,  9 , 7 , 16 ,  5 , 56 ,  4 ,  60.0f , 0.20f , 0.160f },     /* shotgun  : 63 point blank          */
  {  1400 , 17 , 1 ,  3 , 20 , 50 , 10 , 130.0f , 0.08f , 0.018f },     /* rifle    : automatic , wants zoom  */
  {  2000 ,100 , 1 , 60 ,  4 ,120 ,  2 , 150.0f , 0.22f , 0.002f },     /* sniper   : one shot , very slow    */
  {  3000 , 75 , 1 , 30 ,  1 , 80 ,  1 , 150.0f , 0.03f , 0.010f }      /* launcher : a rocket you can dodge  */
};
#define SPARE_MAGS      2               /* spare rounds carried : this many magazines , no more */
#define SWITCH_TICKS    8
#define DOWN_TICKS      (5*TICK_HZ)
#define HEAL_AFTER      (10*TICK_HZ)    /* health creeps back once nothing has hit you this long */
#define HEAT_SHOT       6
#define HEAT_HIT        12
#define HEAT_KO         120
#define HIT_FOOT        7.0f            /* how close a ray has to pass */
#define HIT_CAR         13.0f
#define HIST            8               /* ticks of positions kept : a shot is judged where the shooter saw you */
#define MAX_CRATES      32
#define CRATE_R         14.0f
#define CRATE_BACK      (90*TICK_HZ)
#define MAX_ROCKETS     64
#define ROCKET_STEP     11.0f           /* 220 units/s : twice a runner */
#define ROCKET_BLAST    30.0f
#define ORD_VIEW        450.0f
#define MAX_BAGS        64              /* cash lying about : the oldest goes when there's no room */
#define BAG_TICKS       (60*TICK_HZ)    /* nobody picked it up : gone */

static float histX[HIST][MAX_SLOTS],histY[HIST][MAX_SLOTS];
struct crate { float x,y; uint32_t back; uint16_t id; };
static struct crate crates[MAX_CRATES];
struct rocket { float x,y,dx,dy,left; uint32_t slot,id; uint16_t oid; uint8_t on; };
static struct rocket rockets[MAX_ROCKETS];
static uint16_t nextOrdId = 1;
struct bag { float x,y; uint32_t amount,until,heat; uint16_t id; };    /* amount 0 : a free one ; heat : a dye pack */
static struct bag bags[MAX_BAGS];
static uint32_t nBags = 0;
uint32_t gameDeathDrop = 4;             /* a knockout drops cash/N : DEATH_DROP , 0 = nothing */
static uint64_t gunRng;                 /* its own stream , so USE rolls are not shifted */
static uint64_t statShots = 0 , statKnockouts = 0 , statCrates = 0 , statGuns = 0;
/* this tick's crates and rockets , packed once for every view */
static uint32_t ordN = 0;
static float ordX[MAX_CRATES+MAX_ROCKETS+MAX_BAGS],ordY[MAX_CRATES+MAX_ROCKETS+MAX_BAGS];
static uint8_t ordRec[MAX_CRATES+MAX_ROCKETS+MAX_BAGS][11];     /* u8 kind , u16 id , f32 x , f32 y */

static uint32_t spare_cap(unsigned w) { return (uint32_t) weapons[w].mag * SPARE_MAGS + ((weapons[w].mag<4) ? 2u : 0u); }

static void put_arms(uint32_t slot,uint8_t why)
{
  const struct player * p = &players[slot];
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_ARMS);
  buf_u8(b,p->weapon);
  buf_u8(b,p->owned);
  buf_u8(b,(uint8_t) ((p->reloadDone>tick) ? p->reloadDone-tick : 0));
  buf_u8(b,why);
  for (int w=0; w<WEAPONS; w++) { buf_u8(b,p->mag[w]); buf_u8(b,p->spare[w]); }
  frame_end(b,a);
}

static void add_heat(struct player * p,uint32_t heat)
{
  p->heat += heat;
  if (p->heat>=HEAT_BUST) { p->heat = HEAT_BUST-1; }       /* the police can bust you for it ; the gun alone doesn't */
}

static void on_arms(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  const unsigned w = e->u8;
  if ( (w<1) || (w>=WEAPONS) ) { reject(slot,C_ARMS,ARMS_NO_SUCH); return; }
  if (p->owned & (1u<<w)) { reject(slot,C_ARMS,ARMS_OWNED); return; }
  if (!spend(slot,weapons[w].price)) { reject(slot,C_ARMS,ARMS_NO_CASH); return; }
  p->owned |= (uint8_t) (1u<<w);
  p->mag[w] = weapons[w].mag;                              /* one magazine , and that's the lot */
  p->weapon = (uint8_t) w;
  p->reloadDone = 0;
  p->nextShot = tick+SWITCH_TICKS;
  statGuns++;
  put_arms(slot,ARMS_BOUGHT);
  put_wallet(slot,WALLET_GUN);
}

static void on_weapon(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  const unsigned w = e->u8;
  if ( (w>=WEAPONS) || (!(p->owned & (1u<<w))) || (w==p->weapon) ) { return; }
  p->weapon = (uint8_t) w;
  p->reloadDone = 0;                                       /* switching drops the reload */
  if (p->nextShot<tick+SWITCH_TICKS) { p->nextShot = tick+SWITCH_TICKS; }
  put_arms(slot,ARMS_SWITCH);
}

static void on_reload(uint32_t slot)
{
  struct player * p = &players[slot];
  const unsigned w = p->weapon;
  if ( (w==0) || p->reloadDone || (p->mag[w]>=weapons[w].mag) || (p->spare[w]==0) ) { return; }
  p->reloadDone = tick+weapons[w].reload;
  put_arms(slot,ARMS_RELOAD);
}

/* how far a shot gets from ( x , y ) along ( dx , dy ) before a building stops it */
static float clear_run(float x,float y,float dx,float dy,float range)
{
  for (float t=4.0f; t<range; t+=4.0f)
  {
    const float px = x+dx*t , py = y+dy*t;
    if ( (px<0.0f) || (py<0.0f) || (px>WORLD_SIZE) || (py>WORLD_SIZE) || (!walkable(px,py)) ) { return t; }
  }
  return range;
}

static void health_changed(struct player * p,uint8_t what,uint32_t by)
{
  /* two hits in one tick : a knockout is never overwritten by what follows it */
  if ( (p->healthTick==tick+1) && (p->healthWhat==HEALTH_DOWN) ) { return; }
  p->healthTick = tick+1;
  p->healthWhat = what;
  p->healthBy = by;
}

static void bag_drop(float x,float y,uint32_t amount,uint32_t heat)
{
  struct bag * b = &bags[0];
  for (uint32_t i=0; i<MAX_BAGS; i++)
  {
    if (!bags[i].amount) { b = &bags[i]; break; }
    if (bags[i].until<b->until) { b = &bags[i]; }
  }
  if (!b->amount) { nBags++; }
  b->x = x; b->y = y; b->amount = amount; b->heat = heat; b->until = tick+BAG_TICKS; b->id = nextOrdId++;
}

static void knock_out(uint32_t q,uint32_t by)
{
  struct player * p = &players[q];
  const uint32_t lost = gameDeathDrop ? p->cash/gameDeathDrop : 0;
  p->cash -= lost;
  if (lost) { bag_drop(xs[q],ys[q],lost,0); }             /* it stays where they fell , for whoever gets there */
  p->hp = HP_MAX;
  p->downUntil = tick+DOWN_TICKS;
  p->wakeAt = tick+1;                   /* next tick , so everybody there is told first */
  p->reloadDone = 0;
  statKnockouts++;
  health_changed(p,HEALTH_DOWN,(by==q) ? 0 : ids[by]);
  if (by!=q)
  {
    struct player * k = &players[by];
    add_heat(k,HEAT_KO);
    /* half their spare rounds : yours , for the guns you have too ( the rest are gone ) */
    for (int w=1; w<WEAPONS; w++)
    {
      const uint32_t take = (p->spare[w]+1u)/2u;
      p->spare[w] = (uint8_t) (p->spare[w]-take);
      if (k->owned & (1u<<w))
      {
        uint32_t has = k->spare[w]+take;
        k->spare[w] = (uint8_t) ((has>spare_cap((unsigned) w)) ? spare_cap((unsigned) w) : has);
      }
    }
    put_arms(by,ARMS_LOOT);
    put_wallet(by,WALLET_KO);
  }
  put_arms(q,ARMS_LOOT);
  put_wallet(q,WALLET_KO);
  if (lost>=250) { put_feed(&bcast,FEED_KNOCKOUT,q,(uint16_t) ((lost>65535u) ? 65535u : lost)); }
}

/* Whoever is knocked out wakes up on the pavement outside the hospital ( the one building of kind H in city.json :
 * cells 282-295 x 154-161 , its door facing south ) , on foot , with the police off their back.
 *
 * NOTE : this is the one place where something other than the core movement rule changes a position
 * ( docs/CORE.md -> The world ). It only ever follows a knockout , and only players with weapons cause those , so
 * the load test's bots , which never send an extension message , never see it. */
#define HOSPITAL_X0     7060.0f
#define HOSPITAL_X1     7390.0f
#define HOSPITAL_Y0     4056.0f
#define HOSPITAL_Y1     4096.0f
static void hospital_wake(uint32_t slot)
{
  struct player * p = &players[slot];
  p->wakeAt = 0;
  for (int t=0; t<32; t++)
  {
    const float x = HOSPITAL_X0 + (float) sm_f64(&gunRng)*(HOSPITAL_X1-HOSPITAL_X0);
    const float y = HOSPITAL_Y0 + (float) sm_f64(&gunRng)*(HOSPITAL_Y1-HOSPITAL_Y0);
    if (!walkable(x,y)) { continue; }
    xs[slot] = x;
    ys[slot] = y;
    layers[slot] = LAYER_FOOT;
    p->born = tick;                                         /* no shot is judged against where they were */
    p->heat = 0;
    p->tipUntil = 0;
    if (p->chase) { chase_end(p->chase-1u,0); }
    put_wallet(slot,WALLET_KO);
    return;
  }
}

static void hurt(uint32_t q,uint32_t by,uint32_t damage)
{
  struct player * p = &players[q];
  if ( (tick<p->downUntil) || (tick<p->safeUntil) ) { return; }
  if (layers[q]==LAYER_CAR) { damage = (damage+1)/2; }
  if (damage==0) { return; }
  p->lastHurt = tick;
  if (damage>=p->hp) { knock_out(q,by); return; }
  p->hp = (uint8_t) (p->hp-damage);
  health_changed(p,HEALTH_HURT,ids[by]);
}

/* Everyone whose cell touches the box , from last tick's grid. The box is padded for how far they've moved since. */
#define MAX_NEAR 4096
static uint32_t near_players(float x0,float y0,float x1,float y1,uint32_t * out)
{
  const float pad = (float) HIST*STEP + HIT_CAR;
  const uint32_t cx0 = cell_of(x0-pad) , cx1 = cell_of(x1+pad) , cy0 = cell_of(y0-pad) , cy1 = cell_of(y1+pad);
  uint32_t n = 0;
  for (uint32_t gy=cy0; gy<=cy1; gy++)
  {
    const uint32_t a = cellStart[gy*GRID+cx0] , b = cellStart[gy*GRID+cx1+1];
    for (uint32_t k=a; (k<b) && (n<MAX_NEAR); k++)
    {
      const uint32_t q = gSlot[k];
      if (alive[q] && (ids[q]==gId[k])) { out[n++] = q; }
    }
  }
  return n;
}

/* ------------------------------------------------------------------ carjacking
 * On foot , on the road beside a car going 50 units/s or less , C_JACK pulls its driver out and you drive off in
 * it. The two of you swap : you get their car , they get yours if you had one ( you left it at the kerb ) , or
 * nothing. It puts JACK_HEAT on you , well over a star , so whoever you jacked can tip the police off about you
 * ( and a tip-off on top of a carjacking is three stars ). They can't be jacked again for JACK_SAFE , you can't
 * jack again for JACK_COOL , and for JACK_GRACE nobody can drag you out of it : time to put your foot down , because
 * after that they can take it straight back.
 *
 * NOTE : this changes the layers of two players , which only the core LAYER message does otherwise. It moves
 * nobody : both stay where they are , on cells that allow the layer they're given ( the jacker is on asphalt , and
 * asphalt is walkable ). And only a player who has bought a car ( an extension message ) is ever in one to be
 * jacked , so the load test's bots never see it. */
#define JACK_R          24.0f
#define JACK_SLOW       2.5f            /* units a tick : 50 units/s , over the last JACK_TICKS */
#define JACK_TICKS      4
#define JACK_HEAT       150
#define JACK_SAFE       (10*TICK_HZ)
#define JACK_COOL       (5*TICK_HZ)
#define JACK_GRACE      (3*TICK_HZ)
static uint64_t statJacks = 0;

static void put_jack(uint32_t slot,uint8_t what,uint32_t other,uint8_t carNow,uint8_t carBefore)
{
  struct buf * b = &views[slot].ev;
  uint32_t a = frame_begin(b,S_JACK);
  buf_u8(b,what);
  buf_u32(b,ids[other]);
  buf_u8(b,carNow);
  buf_u8(b,carBefore);
  frame_end(b,a);
}

static void on_jack(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  if ( (layers[slot]!=LAYER_FOOT) || (tick<p->downUntil) || (p->wakeAt) ) { reject(slot,C_JACK,JACK_NOT_FOOT); return; }
  uint32_t q = 0xFFFFFFFFu;
  for (uint32_t i=0; i<maxSlot; i++) { if (alive[i] && (ids[i]==e->seq)) { q = i; break; } }
  if ( (q==0xFFFFFFFFu) || (q==slot) || (layers[q]!=LAYER_CAR) ) { reject(slot,C_JACK,JACK_NOT_NEAR); return; }
  const float dx = xs[q]-xs[slot] , dy = ys[q]-ys[slot];
  if (dx*dx+dy*dy>JACK_R*JACK_R) { reject(slot,C_JACK,JACK_NOT_NEAR); return; }
  struct player * v = &players[q];
  if ( (tick<p->jackReady) || (tick<v->jackSafe) || (tick<v->safeUntil) || (tick<v->downUntil) )
     { reject(slot,C_JACK,JACK_NOT_NOW); return; }
  /* how far they've come over the last JACK_TICKS ( xs is where the last tick left them ) */
  if ( (tick>JACK_TICKS+1) && ((int32_t) (tick-JACK_TICKS-1-v->born)>0) )
  {
    const uint32_t h = (tick-JACK_TICKS-1) % HIST;
    const float mx = xs[q]-histX[h][q] , my = ys[q]-histY[h][q];
    const float far = JACK_SLOW*(float) JACK_TICKS;
    if (mx*mx+my*my>far*far) { reject(slot,C_JACK,JACK_TOO_FAST); return; }
  }
  if (!terrain_allows(cell_of(ys[slot])*GRID+cell_of(xs[slot]),LAYER_CAR)) { reject(slot,C_JACK,JACK_NOT_ROAD); return; }

  const uint8_t mine = p->car , theirs = v->car;
  p->car = theirs;
  p->unlocked |= (uint8_t) (1u<<LAYER_CAR);
  v->car = mine;
  if (!mine) { v->unlocked &= (uint8_t) ~(1u<<LAYER_CAR); }
  layers[slot] = LAYER_CAR;
  layers[q]    = LAYER_FOOT;
  p->jackReady = tick+JACK_COOL;
  p->jackSafe  = tick+JACK_GRACE;
  v->jackSafe  = tick+JACK_SAFE;
  add_heat(p,JACK_HEAT);
  statJacks++;
  put_jack(slot,JACK_TOOK,q,theirs,mine);
  put_jack(q,JACK_LOST,slot,mine,theirs);
  put_wallet(slot,WALLET_JACK);
  put_wallet(q,WALLET_JACK);
  put_feed(&bcast,FEED_JACK,slot,(uint16_t) theirs);
}

/* ------------------------------------------------------------------ the armoured van
 * Every few minutes a security van leaves one part of the city for another with the takings , on the streets , at
 * 72 units/s : a car flat out catches it , and so does anyone on foot. Everyone hears where from and where to , half
 * a minute before it pulls out ( S_VAN ) , and can see it ( S_VANPOS ) : while it's loading its doors are shut and
 * nothing gets through the armour , so that's the time to get a crew together. Its armour takes VAN_HP of anything : bullets , punches , rockets
 * ( double ). Every hit on it draws heat , so a crew working on it soon has the police on them. When the armour gives ,
 * the van stops dead and its cash goes all over the street in VAN_BAGS bags , for whoever gets there , and every bag
 * has a dye pack in it : VAN_BAG_HEAT when you pick it up. If it gets where it's going , or runs out of time , nobody
 * gets anything. Like the police , the van is the game's own : not a player , never in STATE , nothing of it moves
 * anybody. It drives down a breadth-first field over the asphalt from where it's going , with the police's steering. */
#define VAN_GAP         (150*TICK_HZ)   /* and the next one this long after the last is over */
#define VAN_HP          450
#define VAN_SCALE       0.75f           /* of a police car's speed : 72 units/s on asphalt */
#define VAN_R           15.0f           /* how close a shot has to pass ( it's a big van ) */
#define VAN_BAGS        10
#define VAN_HEAT_HIT    20
#define VAN_BAG_HEAT    90
#define VAN_WRECK       (25*TICK_HZ)    /* the wreck stays this long */
#define VAN_VIEW        450.0f          /* every tick this near , twice a second further off */
#define VAN_ARRIVE_R    40.0f

static struct cop van;                  /* x , y , h : steered like a police car */
static uint32_t vanState = 0 , vanNo = 0 , vanHp = 0 , vanLoot = 0 , vanDue = 0 , vanNextAt = 0;
static uint32_t vanWreckUntil = 0 , vanBorn = 0 , vanBy = 0 , vanByLen = 0 , vanDepart = 0;
static char vanByName[NAME_MAX_BYTES+1];
static float vanFromX , vanFromY , vanToX , vanToY;
static float vanHX[HIST] , vanHY[HIST];
static uint16_t * vanDist = 0;          /* streets from the van's destination , in cells ( 0xFFFF = not reached ) */
static uint64_t vanRng , statVans = 0 , statVansCracked = 0;
static uint8_t vanRec[11];              /* this tick's S_VANPOS body , for every view */
static int vanShown = 0;

/* breadth-first over the asphalt from ( c , r ) , the whole city */
static void van_field(int c,int r)
{
  memset(vanDist,0xFF,sizeof(uint16_t)*GRID*GRID);
  uint32_t head = 0 , tail = 0;
  vanDist[r*GRID+c] = 0;
  raceQueue[tail++] = (uint32_t) (r*GRID+c);
  static const int dc[4] = { 1 , -1 , 0 , 0 } , dr[4] = { 0 , 0 , 1 , -1 };
  while (head<tail)
  {
    const uint32_t at = raceQueue[head++];
    const int ac = (int) (at % GRID) , ar = (int) (at / GRID);
    for (int k=0; k<4; k++)
    {
      const int nc = ac+dc[k] , nr = ar+dr[k];
      if (!car_cell(nc,nr)) { continue; }
      const uint32_t n = (uint32_t) (nr*GRID+nc);
      if (vanDist[n]!=0xFFFF) { continue; }
      vanDist[n] = (uint16_t) (vanDist[at]+1);
      raceQueue[tail++] = n;
    }
  }
}

/* from a wide street somewhere to another 2,500 - 4,000 units off that isn't much more winding to drive than far :
 * the cells along the streets , or 0 */
static uint32_t van_route(void)
{
  if ( (vanDist==0) || (raceQueue==0) ) { return 0; }
  for (int attempt=0; attempt<4; attempt++)                  /* a few a tick : a field is a flood of the whole city */
  {
    int c0,r0,c1,r1;
    if (!race_snap(800.0+8400.0*sm_f64(&vanRng),800.0+8400.0*sm_f64(&vanRng),&c0,&r0)) { continue; }
    const double x0 = ((double) c0+0.5)*CELL , y0 = ((double) r0+0.5)*CELL;
    const double d = 2500.0+1500.0*sm_f64(&vanRng) , a = 6.283185307179586*sm_f64(&vanRng);
    const double x = x0+cos(a)*d , y = y0+sin(a)*d;
    if ( (x<300.0) || (y<300.0) || (x>9700.0) || (y>9700.0) ) { continue; }
    if (!race_snap(x,y,&c1,&r1)) { continue; }
    van_field(c1,r1);
    const uint32_t cells = vanDist[r0*GRID+c0];
    const double x1 = ((double) c1+0.5)*CELL , y1 = ((double) r1+0.5)*CELL;
    if ( (cells==0xFFFF) || ((double) cells*CELL>2.2*hypot(x1-x0,y1-y0)) ) { continue; }
    vanFromX = (float) x0; vanFromY = (float) y0; vanToX = (float) x1; vanToY = (float) y1;
    return cells;
  }
  return 0;
}

/* three cells down the field from where the van is ( back to the asphalt first if it ran wide onto a kerb ) */
static void van_aim(float * ax,float * ay)
{
  int cx = (int) cell_of(van.x) , cy = (int) cell_of(van.y);
  *ax = vanToX; *ay = vanToY;
  uint16_t here = vanDist[cy*GRID+cx];
  if (here==0xFFFF)
  {
    int bx = cx , by = cy;
    for (int dy=-2; dy<=2; dy++) { for (int dx=-2; dx<=2; dx++)
    {
      const int nx = cx+dx , ny = cy+dy;
      if ( (nx<0) || (ny<0) || (nx>=GRID) || (ny>=GRID) ) { continue; }
      if (vanDist[ny*GRID+nx]<here) { here = vanDist[ny*GRID+nx]; bx = nx; by = ny; }
    } }
    if (here==0xFFFF) { return; }
    cx = bx; cy = by;
  }
  if (here<=3) { return; }
  for (int s=0; s<3; s++)
  {
    int bx = cx , by = cy;
    uint16_t best = here;
    if ( (cx+1<GRID) && (vanDist[cy*GRID+cx+1]<best) )   { best = vanDist[cy*GRID+cx+1];   bx = cx+1; by = cy; }
    if ( (cx>0)      && (vanDist[cy*GRID+cx-1]<best) )   { best = vanDist[cy*GRID+cx-1];   bx = cx-1; by = cy; }
    if ( (cy+1<GRID) && (vanDist[(cy+1)*GRID+cx]<best) ) { best = vanDist[(cy+1)*GRID+cx]; bx = cx; by = cy+1; }
    if ( (cy>0)      && (vanDist[(cy-1)*GRID+cx]<best) ) { best = vanDist[(cy-1)*GRID+cx]; bx = cx; by = cy-1; }
    if (best==here) { break; }
    cx = bx; cy = by; here = best;
  }
  *ax = ((float) cx + 0.5f) * CELL;
  *ay = ((float) cy + 0.5f) * CELL;
}

/* S_VAN into vanFrame ( kept for players who join while it's out ) and out to everyone */
static void van_broadcast(void)
{
  vanFrame.len = 0;
  struct buf * b = &vanFrame;
  uint32_t a = frame_begin(b,S_VAN);
  buf_u8(b,(uint8_t) vanState);
  buf_u32(b,vanNo);
  buf_f32(b,vanFromX); buf_f32(b,vanFromY); buf_f32(b,vanToX); buf_f32(b,vanToY);
  buf_u16(b,VAN_HP);
  buf_u32(b,vanLoot);
  buf_u32(b,vanDue);
  buf_u32(b,vanDepart);
  buf_u32(b,(vanState==VAN_CRACKED) ? vanBy : 0);
  buf_str(b,vanByName,(vanState==VAN_CRACKED) ? vanByLen : 0);
  frame_end(b,a);
  buf_bytes(&bcast,vanFrame.p,vanFrame.len);
  if ( (vanState==VAN_SAFE) || (vanState==VAN_GONE) ) { vanFrame.len = 0; }   /* nothing for players who join now */
}

static void van_announce(void)
{
  const uint32_t cells = van_route();
  if (cells==0) { vanNextAt = tick+TICK_HZ; return; }        /* no route this time : try again in a second */
  van.x = vanFromX; van.y = vanFromY;
  float ax , ay;
  van_aim(&ax,&ay);
  van.h = atan2f(ay-van.y,ax-van.x);
  for (int i=0; i<HIST; i++) { vanHX[i] = van.x; vanHY[i] = van.y; }
  vanNo++;
  vanHp = VAN_HP;
  vanLoot = 2400u + (uint32_t) (sm_next(&vanRng) % 13u) * 100u;
  vanBorn = tick;
  vanDepart = tick + vanLoadSecs*TICK_HZ;
  vanDue = vanDepart + (uint32_t) ((double) cells*CELL / (COP_ROAD_STEP*VAN_SCALE) * 1.6) + 20*TICK_HZ;
  vanState = VAN_OUT;
  vanByLen = 0;
  statVans++;
  van_broadcast();
}

/* the armour gives : the van stops , and the cash goes everywhere */
static void van_crack(uint32_t slot)
{
  vanState = VAN_CRACKED;
  vanHp = 0;
  vanWreckUntil = tick+VAN_WRECK;
  vanBy = ids[slot];
  vanByLen = players[slot].nameLen;
  memcpy(vanByName,players[slot].name,vanByLen);
  statVansCracked++;
  uint32_t left = vanLoot;
  for (uint32_t i=0; i<VAN_BAGS; i++)
  {
    const uint32_t amount = (i==VAN_BAGS-1) ? left : vanLoot/VAN_BAGS;
    left -= amount;
    float x = van.x , y = van.y;
    for (int t=0; t<24; t++)
    {
      const double d = 10.0+30.0*sm_f64(&vanRng) , a = 6.283185307179586*sm_f64(&vanRng);
      const float bx = van.x+(float) (cos(a)*d) , by = van.y+(float) (sin(a)*d);
      if ( (bx>0.0f) && (by>0.0f) && (bx<WORLD_SIZE) && (by<WORLD_SIZE) && walkable(bx,by) ) { x = bx; y = by; break; }
    }
    bag_drop(x,y,amount,VAN_BAG_HEAT);
  }
  put_feed(&bcast,FEED_VAN_CRACKED,slot,(uint16_t) (vanLoot/10u));
  van_broadcast();
}

/* a hit on the van , by whoever's in slot */
static void van_damage(uint32_t slot,uint32_t damage)
{
  if ( (vanState!=VAN_OUT) || (damage==0) || ((int32_t) (tick-vanDepart)<0) ) { return; }   /* loading : shut tight */
  add_heat(&players[slot],VAN_HEAT_HIT);
  if (damage>=vanHp) { van_crack(slot); return; }
  vanHp -= damage;
}

/* where the van was on the tick a shooter was looking at */
static void van_seen(uint32_t seen,float * x,float * y)
{
  *x = van.x; *y = van.y;
  if ( (tick>=HIST) && ((int32_t) (seen-vanBorn)>0) && ((int32_t) (tick-seen)<HIST) ) { *x = vanHX[seen % HIST]; *y = vanHY[seen % HIST]; }
}

/* does a shot from ( x , y ) along ( dx , dy ) hit the van before `reach` ? how far along , then */
static int van_ray(float x,float y,float dx,float dy,float reach,uint32_t seen,float * along)
{
  if (vanState!=VAN_OUT) { return 0; }
  float tx , ty;
  van_seen(seen,&tx,&ty);
  const float ex = tx-x , ey = ty-y;
  float a = ex*dx+ey*dy;
  if (fabsf(ex*dy-ey*dx)>VAN_R) { return 0; }
  a -= VAN_R*0.5f;                                          /* its near side , not its middle */
  if (a<0.0f) { a = 0.0f; }
  if ( (ex*dx+ey*dy<0.0f) || (a>reach) ) { return 0; }
  *along = a;
  return 1;
}

static void van_tick(void)
{
  if (vanState==0)
  {
    if ((int32_t) (tick-vanNextAt)>=0) { van_announce(); }
    vanShown = 0;
    return;
  }
  if (vanState==VAN_OUT)
  {
    const float dx = vanToX-van.x , dy = vanToY-van.y;
    if ( (dx*dx+dy*dy<=VAN_ARRIVE_R*VAN_ARRIVE_R) || ((int32_t) (tick-vanDue)>=0) )
    {
      vanState = VAN_SAFE;
      van_broadcast();
      put_feed(&bcast,FEED_VAN_SAFE,0xFFFFFFFFu,0);
      vanState = 0;
      vanShown = 0;
      vanNextAt = tick+VAN_GAP;
      return;
    }
    if ((int32_t) (tick-vanDepart)>=0)
    {
      float ax , ay;
      van_aim(&ax,&ay);
      cop_drive(&van,ax,ay,VAN_SCALE);
    }
  }
  else if ( (vanState==VAN_CRACKED) && ((int32_t) (tick-vanWreckUntil)>=0) )
  {
    vanState = VAN_GONE;
    van_broadcast();
    vanState = 0;
    vanShown = 0;
    vanNextAt = tick+VAN_GAP;
    return;
  }
  vanHX[tick % HIST] = van.x;
  vanHY[tick % HIST] = van.y;
  memcpy(vanRec,&van.x,4);
  memcpy(vanRec+4,&van.y,4);
  float h = van.h; if (h<0.0f) { h += 2.0f*(float) M_PI; }
  vanRec[8] = (uint8_t) ((int) (h*(256.0f/(2.0f*(float) M_PI))) & 0xFF);
  wr_u16(vanRec+9,(uint16_t) vanHp);
  vanShown = 1;
}

/* ------------------------------------------------------------------ lockups
 * Six lock-up garages round the city , found on the terrain map at start ( the nearest bit of pavement to each of six
 * points with a building behind it and the street in front ) and sent to every player on join. At one , on foot or
 * in a car , C_STASH 1 puts all your cash in it and C_STASH 0 takes it all out. What's in a lockup is safe : busts ,
 * the police and knockouts only ever take cash. But not with a star on you : you'd lead them straight to it. Dale
 * ( cars and guns ) takes what your cash doesn't cover out of the lockup himself. */
#define MAX_LOCKUPS     6
#define LOCKUP_R        35.0f
static float lockX[MAX_LOCKUPS],lockY[MAX_LOCKUPS];
static uint32_t nLockups = 0;
static uint64_t statStashed = 0;

static void lockups_init(void)
{
  static const float anchor[MAX_LOCKUPS][2] = { {2500,2500},{7500,2500},{5000,3600},{5000,6400},{2500,7500},{7500,7500} };
  static const int nb[4][2] = { {1,0} , {-1,0} , {0,1} , {0,-1} };
  for (int a=0; a<MAX_LOCKUPS; a++)
  {
    const int ac = (int) (anchor[a][0]/CELL) , ar = (int) (anchor[a][1]/CELL);
    int found = 0;
    for (int rr=0; (rr<60) && (!found); rr++)
    {
      for (int dr=-rr; (dr<=rr) && (!found); dr++)
      {
        for (int dc=-rr; (dc<=rr) && (!found); dc++)
        {
          if ( (abs(dc)!=rr) && (abs(dr)!=rr) ) { continue; }
          const int c = ac+dc , r = ar+dr;
          if ( (c<1) || (r<1) || (c>=GRID-1) || (r>=GRID-1) ) { continue; }
          const uint8_t cell = terrainCells[r*GRID+c];
          if ( (!(cell & 1u)) || car_cell(c,r) ) { continue; }          /* pavement : you can stand there , no car can */
          for (int k=0; (k<4) && (!found); k++)
          {
            const int fc = c+nb[k][0] , fr = r+nb[k][1] , bc = c-nb[k][0] , br = r-nb[k][1];
            if ( car_cell(fc,fr) && (terrainCells[br*GRID+bc]==0) )      /* the street in front , a building behind */
            {
              lockX[nLockups] = ((float) c+0.5f)*CELL;
              lockY[nLockups] = ((float) r+0.5f)*CELL;
              nLockups++;
              found = 1;
            }
          }
        }
      }
    }
  }
  uint32_t at = frame_begin(&lockupsFrame,S_LOCKUPS);
  buf_u8(&lockupsFrame,(uint8_t) nLockups);
  for (uint32_t i=0; i<nLockups; i++) { buf_f32(&lockupsFrame,lockX[i]); buf_f32(&lockupsFrame,lockY[i]); }
  frame_end(&lockupsFrame,at);
  fprintf(stderr,"starfall: %u lockups\n",nLockups);
}

static void on_stash(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  int here = 0;
  for (uint32_t i=0; i<nLockups; i++)
  {
    const float dx = xs[slot]-lockX[i] , dy = ys[slot]-lockY[i];
    if (dx*dx+dy*dy<=LOCKUP_R*LOCKUP_R) { here = 1; break; }
  }
  if (!here) { reject(slot,C_STASH,STASH_NOT_HERE); return; }
  if (e->u8)
  {
    if (p->heat>=HEAT_STAR) { reject(slot,C_STASH,STASH_HOT); return; }
    if (p->cash==0) { reject(slot,C_STASH,STASH_NOTHING); return; }
    const uint32_t moved = (p->stash>0xFFFFFFFFu-p->cash) ? 0xFFFFFFFFu-p->stash : p->cash;
    p->stash += moved;
    p->cash -= moved;
    statStashed++;
    put_stash(slot,moved,STASH_IN);
  } else
  {
    if (p->stash==0) { reject(slot,C_STASH,STASH_NOTHING); return; }
    const uint32_t moved = p->stash;
    p->stash = 0;
    give_cash(slot,moved);
    put_stash(slot,moved,STASH_OUT);
  }
  put_wallet(slot,WALLET_STASH);
}

static void rocket_blast(struct rocket * r)
{
  r->on = 0;
  if ( (!alive[r->slot]) || (ids[r->slot]!=r->id) ) { return; }     /* whoever fired it has gone */
  uint32_t near[MAX_NEAR];
  const uint32_t n = near_players(r->x-ROCKET_BLAST,r->y-ROCKET_BLAST,r->x+ROCKET_BLAST,r->y+ROCKET_BLAST,near);
  for (uint32_t i=0; i<n; i++)
  {
    const uint32_t q = near[i];
    const float dx = xs[q]-r->x , dy = ys[q]-r->y , d = sqrtf(dx*dx+dy*dy);
    if (d>ROCKET_BLAST) { continue; }
    if ( (d>1.0f) && (clear_run(r->x,r->y,dx/d,dy/d,d)<d) ) { continue; }   /* behind a wall */
    uint32_t damage = (uint32_t) ((float) weapons[6].damage * (1.0f - 0.7f*d/ROCKET_BLAST));
    if (q==r->slot) { damage /= 2; }
    hurt(q,r->slot,damage);
  }
  if (vanState==VAN_OUT)
  {
    const float dx = van.x-r->x , dy = van.y-r->y;
    float d = sqrtf(dx*dx+dy*dy)-VAN_R*0.5f;
    if (d<0.0f) { d = 0.0f; }
    if (d<=ROCKET_BLAST) { van_damage(r->slot,(uint32_t) (2.0f*(float) weapons[6].damage*(1.0f-0.7f*d/ROCKET_BLAST))); }
  }
  struct player * p = &players[r->slot];                    /* seen as a shot of no length : the bang */
  p->shotTick = tick+1;
  p->shotWeapon = WEAPONS;                                  /* WEAPONS in S_SHOT : an explosion at ( ex , ey ) */
  p->shotX = r->x;
  p->shotY = r->y;
}

static void on_shoot(uint32_t slot,const struct event * e)
{
  struct player * p = &players[slot];
  const unsigned w = p->weapon;
  const struct weapon * g = &weapons[w];
  if (layers[slot]==LAYER_CAR) { reject(slot,C_SHOOT,SHOOT_IN_CAR); return; }
  if (tick<p->downUntil) { reject(slot,C_SHOOT,SHOOT_DOWN); return; }
  if ( (!isfinite(e->dx)) || p->reloadDone ) { return; }
  if (tick+1<p->nextShot) { return; }                       /* too soon ( a tick of network jitter is forgiven ) */
  if (w && (p->mag[w]==0))
  {
    if (p->spare[w]) { on_reload(slot); } else { reject(slot,C_SHOOT,SHOOT_EMPTY); }
    return;
  }
  p->nextShot = ((p->nextShot>tick) ? p->nextShot : tick) + g->interval;
  p->safeUntil = 0;                                         /* start shooting and you can be shot */
  if (w) { p->mag[w]--; statShots++; add_heat(p,HEAT_SHOT); }

  const float x = xs[slot] , y = ys[slot] , aim = e->dx;
  uint32_t near[MAX_NEAR];
  const uint32_t n = near_players(x-g->range,y-g->range,x+g->range,y+g->range,near);
  /* where they stood on the tick the shooter was looking at , no further back than the history */
  uint32_t seen = e->seq;
  if ( (int32_t) (tick-seen)<1 ) { seen = tick-1; }
  if ( tick-seen>HIST-1 ) { seen = tick-(HIST-1); }
  if (tick<HIST) { seen = tick; }
  const float spread = e->u8 ? g->zoomSpread : g->spread;
  float endX = x , endY = y;
  int landed = 0;

  for (uint32_t pellet=0; pellet<g->pellets; pellet++)
  {
    const float a = aim + (float) (sm_f64(&gunRng)*2.0-1.0) * spread;
    const float dx = cosf(a) , dy = sinf(a);
    float reach = clear_run(x,y,dx,dy,g->range);
    if (w==6)
    {
      for (uint32_t i=0; i<MAX_ROCKETS; i++)
      {
        struct rocket * r = &rockets[i];
        if (r->on) { continue; }
        r->on = 1; r->x = x; r->y = y; r->dx = dx; r->dy = dy; r->left = g->range; r->slot = slot; r->id = ids[slot];
        r->oid = nextOrdId++;
        break;
      }
      endX = x+dx*16.0f; endY = y+dy*16.0f;
      break;
    }
    uint32_t hit = 0xFFFFFFFFu;
    for (uint32_t i=0; i<n; i++)
    {
      const uint32_t q = near[i];
      if (q==slot) { continue; }
      float tx = xs[q] , ty = ys[q];
      if ( (tick>=HIST) && ((int32_t) (seen-players[q].born)>0) ) { tx = histX[seen % HIST][q]; ty = histY[seen % HIST][q]; }
      const float ex = tx-x , ey = ty-y , along = ex*dx+ey*dy;
      const float r = (layers[q]==LAYER_CAR) ? HIT_CAR : HIT_FOOT;
      if ( (along<0.0f) || (along>reach) ) { continue; }
      const float side = ex*dy-ey*dx;
      if (fabsf(side) > ((w==0) ? HIT_FOOT*2.0f : r)) { continue; }
      reach = along;
      hit = q;
    }
    float va;
    if (van_ray(x,y,dx,dy,reach,seen,&va)) { reach = va; hit = 0xFFFFFFFEu; }     /* the van's nearer */
    endX = x+dx*reach; endY = y+dy*reach;
    if (hit==0xFFFFFFFEu) { van_damage(slot,g->damage); }
    else if (hit!=0xFFFFFFFFu) { hurt(hit,slot,g->damage); landed = 1; }
  }
  if (landed) { add_heat(p,HEAT_HIT); }
  p->shotTick = tick+1;
  p->shotWeapon = (uint8_t) w;
  p->shotX = endX;
  p->shotY = endY;
  if (w) { put_arms(slot,ARMS_FIRED); put_wallet(slot,WALLET_HUSTLE); }
}

static void crate_place(struct crate * c)
{
  for (int t=0; t<256; t++)
  {
    const float x = (float) (250.0+sm_f64(&gunRng)*9500.0) , y = (float) (250.0+sm_f64(&gunRng)*9500.0);
    if (!walkable(x,y)) { continue; }
    c->x = x; c->y = y; c->back = 0; c->id = nextOrdId++;
    return;
  }
  c->back = tick+CRATE_BACK;
}

/* a player with a gun on foot over a crate : rounds for one of their guns that has room */
static void crate_check(uint32_t slot)
{
  struct player * p = &players[slot];
  for (uint32_t i=0; i<MAX_CRATES; i++)
  {
    struct crate * c = &crates[i];
    if (c->back) { continue; }
    const float dx = xs[slot]-c->x , dy = ys[slot]-c->y;
    if (dx*dx+dy*dy>CRATE_R*CRATE_R) { continue; }
    unsigned room[WEAPONS] , nRoom = 0;
    for (unsigned w=1; w<WEAPONS; w++) { if ( (p->owned & (1u<<w)) && (p->spare[w]<spare_cap(w)) ) { room[nRoom++] = w; } }
    if (nRoom==0) { return; }                               /* full up : it stays for somebody else */
    const unsigned w = room[sm_next(&gunRng) % nRoom];
    const uint32_t has = p->spare[w]+weapons[w].crate;
    p->spare[w] = (uint8_t) ((has>spare_cap(w)) ? spare_cap(w) : has);
    c->back = tick+CRATE_BACK;
    statCrates++;
    put_arms(slot,ARMS_CRATE);
    return;
  }
}

/* anyone on foot over a bag of cash takes it ( not the one who just dropped it : they're down ) */
static void bag_check(uint32_t slot)
{
  for (uint32_t i=0; i<MAX_BAGS; i++)
  {
    struct bag * b = &bags[i];
    if (!b->amount) { continue; }
    const float dx = xs[slot]-b->x , dy = ys[slot]-b->y;
    if (dx*dx+dy*dy>CRATE_R*CRATE_R) { continue; }
    give_cash(slot,b->amount);
    if (b->heat) { add_heat(&players[slot],b->heat); }             /* the van's bags have a dye pack in them */
    b->amount = 0;
    nBags--;
    put_wallet(slot,WALLET_PICKUP);
    return;
  }
}

/* every tick , for each player */
static void arms_tick(uint32_t slot)
{
  struct player * p = &players[slot];
  if ( p->reloadDone && (tick>=p->reloadDone) )
  {
    const unsigned w = p->weapon;
    uint32_t n = (uint32_t) weapons[w].mag - p->mag[w];
    if (n>p->spare[w]) { n = p->spare[w]; }
    p->mag[w] = (uint8_t) (p->mag[w]+n);
    p->spare[w] = (uint8_t) (p->spare[w]-n);
    p->reloadDone = 0;
    put_arms(slot,ARMS_RELOAD);
  }
  if ( (p->hp<HP_MAX) && (tick-p->lastHurt>=HEAL_AFTER) && (tick%10==0) )
  {
    p->hp++;
    health_changed(p,HEALTH_NOW,0);
  }
  if ( (p->owned>1) && (layers[slot]==LAYER_FOOT) ) { crate_check(slot); }
  if ( nBags && (layers[slot]==LAYER_FOOT) && (tick>=p->downUntil) ) { bag_check(slot); }
}

static void ord_push(uint8_t kind,uint16_t id,float x,float y)
{
  uint8_t * r = ordRec[ordN];
  r[0] = kind;
  wr_u16(r+1,id);
  memcpy(r+3,&x,4);
  memcpy(r+7,&y,4);
  ordX[ordN] = x;
  ordY[ordN] = y;
  ordN++;
}

/* after everyone has moved : remember where , fly the rockets , and pack what there is to see */
static void ordnance_tick(void)
{
  memcpy(histX[tick % HIST],xs,sizeof(float)*maxSlot);
  memcpy(histY[tick % HIST],ys,sizeof(float)*maxSlot);
  ordN = 0;
  for (uint32_t i=0; i<MAX_ROCKETS; i++)
  {
    struct rocket * r = &rockets[i];
    if (!r->on) { continue; }
    uint32_t near[MAX_NEAR];
    const uint32_t n = near_players(r->x-ROCKET_STEP,r->y-ROCKET_STEP,r->x+ROCKET_STEP,r->y+ROCKET_STEP,near);
    for (float t=0.0f; (t<ROCKET_STEP) && r->on; t+=2.75f)
    {
      r->x += r->dx*2.75f; r->y += r->dy*2.75f; r->left -= 2.75f;
      int bang = (r->left<=0.0f) || (r->x<0.0f) || (r->y<0.0f) || (r->x>WORLD_SIZE) || (r->y>WORLD_SIZE) || (!walkable(r->x,r->y));
      if ( (!bang) && (vanState==VAN_OUT) && ((van.x-r->x)*(van.x-r->x)+(van.y-r->y)*(van.y-r->y)<=VAN_R*VAN_R) ) { bang = 1; }
      for (uint32_t k=0; (k<n) && (!bang); k++)
      {
        const uint32_t q = near[k];
        const float dx = xs[q]-r->x , dy = ys[q]-r->y;
        if ( (q!=r->slot) && (dx*dx+dy*dy<=HIT_FOOT*HIT_FOOT) ) { bang = 1; }
      }
      if (bang) { rocket_blast(r); }
    }
    if (r->on) { ord_push(ORD_ROCKET,r->oid,r->x,r->y); }
  }
  /* crates don't move : twice a second is plenty */
  for (uint32_t i=0; i<MAX_CRATES; i++)
  {
    struct crate * c = &crates[i];
    if ( c->back && (tick>=c->back) ) { crate_place(c); }
    if ( (!c->back) && (tick%10==0) ) { ord_push(ORD_CRATE,c->id,c->x,c->y); }
  }
  for (uint32_t i=0; i<MAX_BAGS; i++)
  {
    struct bag * b = &bags[i];
    if (!b->amount) { continue; }
    if (tick>=b->until) { b->amount = 0; nBags--; continue; }
    if (tick%10==0) { ord_push(b->heat ? ORD_HOTCASH : ORD_CASH,b->id,b->x,b->y); }
  }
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
          case EV_BUY   : on_buy((uint32_t) s->slot,e);   break;
          case EV_HORN  : on_horn((uint32_t) s->slot);    break;
          case EV_RUN   : on_run((uint32_t) s->slot,e);   break;
          case EV_TIP   : on_tip((uint32_t) s->slot,e);   break;
          case EV_RACE  : on_race((uint32_t) s->slot,e);  break;
          case EV_SHOOT  : on_shoot((uint32_t) s->slot,e);  break;
          case EV_WEAPON : on_weapon((uint32_t) s->slot,e); break;
          case EV_RELOAD : on_reload((uint32_t) s->slot);   break;
          case EV_ARMS   : on_arms((uint32_t) s->slot,e);   break;
          case EV_STASH  : on_stash((uint32_t) s->slot,e);  break;
          case EV_JACK   : on_jack((uint32_t) s->slot,e);   break;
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
  /* everyone moves at once on the terrain map ( slide along walls , stop in corners ) , 16 ( AVX-512 ) or 8
   * ( AVX2 ) players a step */
  simd_move_terrain(xs,ys,dxs,dys,layers,terrainCells,maxSlot);
  cops_tick();
  const int coolFoot = (tick % HEAT_COOL_FOOT)==0;
  uint32_t driving = 0;
  for (uint32_t s=0; s<maxSlot; s++)
  {
    if (!alive[s]) { continue; }
    struct player * p = &players[s];
    if ( p->wakeAt && (tick>=p->wakeAt) ) { hospital_wake(s); }
    const int car = (layers[s]==LAYER_CAR);
    driving += (uint32_t) car;
    if ( (p->heat>0) && (car || coolFoot) && (!p->chase) ) { p->heat--; }  /* 4 times faster in a car , never in a chase */
    if (p->runDue) { check_run(s); }
    if (car) { shop_check(s); } else { p->inShop = 0; }
    arms_tick(s);
    uint8_t f = car ? (uint8_t) (FLAG_DRIVING | ((p->car-1) & 7)) : (uint8_t) (ids[s] & 7);
    if (tick<p->hustlingUntil) { f |= FLAG_HUSTLING; }
    uint32_t mark = p->heat / HEAT_STAR;                        /* 0 - 5 stars */
    if (tick<p->scoreUntil)  { mark = MARK_SCORE; }
    if (tick<p->bustedUntil) { mark = MARK_BUSTED; }
    flags[s] = (uint8_t) (f | (mark << 4));
  }
  statDriving = driving;
  race_tick();
  van_tick();
  ordnance_tick();

  if (tick % 100==0) { update_board(); }
}

/* The job moves every minute. Before the drain , so a player joining on the very tick it moves is told where
 * it is now , not where it was. */
static void move_job(void)
{
  uint64_t k = tick / HOTSPOT_EVERY;
  if (k!=hsK)
  {
    while (hsK<k) { hotspot_advance(); }
    put_hotspot(&bcast);
    put_feed(&bcast,FEED_JOB,0xFFFFFFFFu,0);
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
  emitN = 0;
  for (uint32_t s=0; s<maxSlot; s++)
  {
    if (!alive[s]) { continue; }
    uint32_t k = cellFill[cellOf[s]]++;
    gSlot[k] = s;
    gId[k]   = ids[s];
    gX[k]    = xs[s];
    gY[k]    = ys[s];
    uint8_t f = 0;
    if ((uint32_t) (tick-players[s].born)<FAR_EVERY) { f |= GF_FRESH; }
    if (players[s].chatIdx>=0) { f |= GF_CHAT; }
    if (players[s].hornTick==tick+1) { f |= GF_HORN; }
    if (players[s].shotTick==tick+1) { f |= GF_SHOT; }
    if (players[s].healthTick==tick+1) { f |= GF_HEALTH; }
    if (players[s].hp<HP_MAX) { f |= GF_HURT; }
    gFl[k] = f;
    if (f & (GF_CHAT|GF_HORN|GF_SHOT|GF_HEALTH)) { emitK[emitN++] = k; }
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
  uint32_t * leaves;                    /* ids that left it */
  uint32_t * chatFrom;                  /* slots whose chat line this viewer hears */
  uint32_t * hornFrom;                  /* ids of the horns this viewer hears */
  uint32_t * shotFrom;                  /* slots whose shot this viewer sees */
  uint32_t * healthOf;                  /* slots whose health this viewer is told */
  uint32_t * candK;                     /* the AOI filter's survivors in one row : grid index ...  */
  float * candD2;                       /* ... and squared distance */
  struct tx * tx;
  uint64_t bytes;
  uint64_t scanNs,packNs;               /* profile : building views , packing them ( sends are in tx ) */
};

/* Stamp everyone in the view list with a fresh generation , so "is q in view ?" is one load. Returns the stamp
 * base ( generation << 32 ) ; an entry in view reads back as base | id. */
static uint64_t stamp_view(const struct view * view,struct wctx * w)
{
  w->gen += 2;
  if (w->gen<2) { memset(w->stamp,0,sizeof(uint64_t)*MAX_SLOTS); w->gen = 2; }
  const uint64_t was = (uint64_t) w->gen << 32;
  for (uint32_t i=0; i<view->visCount; i++)
  {
    uint64_t e = view->vis[i];
    w->stamp[e>>32] = was | (uint32_t) e;
  }
  return was;
}

static void vis_append(struct view * v,uint64_t e)
{
  if (v->visCount==v->visCap)
  {
    v->visCap = (v->visCap==0) ? 64 : v->visCap*2;
    v->vis = (uint64_t *) realloc(v->vis,sizeof(uint64_t)*v->visCap);
    if (v->vis==0) { fprintf(stderr,"starfall: out of memory for a view\n"); abort(); }
  }
  v->vis[v->visCount++] = e;
}

/* STARFALL_CHECKVIS=1 : on the near-ring ticks , also check the rule that lets them skip the view list ( below )
 * and count every player it would have missed. For testing ; it costs a stamp of the whole view per viewer. */
static int checkVis = -1;
static _Atomic uint64_t visMisses = 0;

/* One viewer's tick. Every 4th tick for this viewer ( by its id , so a quarter of the players each tick ) , and
 * on each of its first 4 ticks where it is ( joined , or woke in hospital ) , it is a full survey : everyone within
 * 155 , who came into view ( 150 to enter ) and who left , and a record for everyone in view. That is the far
 * ring's position every 4th tick , and entering and leaving within 4 ticks , as the core asks.
 * On the other three ticks only the near ring ( 50 units ) is scanned , for its every-tick records , and the view
 * list stands. Nobody can be within 50 now and not in view , unless they arrived where they are in the last 4
 * ticks : the last survey was at most 3 ticks ago , we both move at most 5 units a tick , so they were within
 * 50 + 30 = 80 then , and the survey let them in. So only those players ( GF_FRESH ) are looked up in the view
 * list , and let in now if they are not. Chat , horns , shots and health from anyone in view still reach this
 * viewer every tick : the few players doing those this tick ( the grid's emitter list ) are checked one by one. */
static void build_view(uint32_t v,struct wctx * w)
{
  const int64_t tStart = now_ns();
  struct view * view = &views[v];
  uint32_t nSends = 0 , nEnters = 0 , nChat = 0 , nHorn = 0 , nShot = 0 , nHealth = 0 , nLeave = 0;
  const float vx = xs[v] , vy = ys[v];
  const int full = ( ((tick+ids[v]) % FAR_EVERY)==0 ) || ( (uint32_t) (tick-players[v].born) < FAR_EVERY );

  if (full)
  {
    const uint64_t was  = stamp_view(view,w);
    const uint64_t kept = (uint64_t) (w->gen+1) << 32;
    view->visNewCount = 0;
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
        if (!seen) { w->enters[nEnters++] = q; }
        w->sends[nSends++] = k;
        if ( (f & GF_CHAT) && (d2<=AOI*AOI) ) { w->chatFrom[nChat++] = q; }
        if ( (f & GF_HORN) && (d2<=AOI*AOI) ) { w->hornFrom[nHorn++] = ids[q]; }
        if ( (f & GF_SHOT) && (d2<=AOI*AOI) ) { w->shotFrom[nShot++] = q; }
        if ( (f & GF_HEALTH) || ((!seen) && (f & GF_HURT)) ) { w->healthOf[nHealth++] = q; }
      }
    }
    /* LEAVE : whoever was in view and is not now */
    for (uint32_t i=0; i<view->visCount; i++)
    {
      uint64_t e = view->vis[i];
      if (w->stamp[e>>32]!=(kept|(uint32_t) e)) { w->leaves[nLeave++] = (uint32_t) e; }
    }
    /* this survey's view replaces the last one */
    uint64_t * t = view->vis; view->vis = view->visNew; view->visNew = t;
    uint32_t c = view->visCap; view->visCap = view->visNewCap; view->visNewCap = c;
    view->visCount = view->visNewCount;
  }
  else
  {
    uint64_t was = 0;
    int stamped = 0;
    if (checkVis) { was = stamp_view(view,w); stamped = 1; }
    const float R = NEAR;
    const uint32_t y0 = cell_of(vy-R) , y1 = cell_of(vy+R);
    for (uint32_t gy=y0; gy<=y1; gy++)
    {
      float top = (float) gy * CELL , bot = (float) (gy+1) * CELL;
      float dyRow = (vy<top) ? top-vy : (vy>bot) ? vy-bot : 0.0f;
      if (dyRow>R) { continue; }
      float half = sqrtf(R*R - dyRow*dyRow) + 0.01f;
      uint32_t x0 = cell_of(vx-half) , x1 = cell_of(vx+half);
      uint32_t row = gy*GRID;
      uint32_t a = cellStart[row+x0] , b = cellStart[row+x1+1];
      uint32_t m = simd_within(gX,gY,a,b,vx,vy,NEAR*NEAR,w->candK,w->candD2);
      for (uint32_t i=0; i<m; i++)
      {
        uint32_t k = w->candK[i];
        uint32_t q = gSlot[k];
        if (q==v) { continue; }
        uint8_t f = gFl[k];
        if ( (f & GF_FRESH) || checkVis )
        {
          uint32_t id = gId[k];
          if (!stamped) { was = stamp_view(view,w); stamped = 1; }
          if (w->stamp[q]!=(was|id))
          {
            if (!(f & GF_FRESH)) { atomic_fetch_add_explicit(&visMisses,1,memory_order_relaxed); }
            /* not in view : let them in now. If their slot is in the list under someone who has gone , that
             * one leaves first. */
            if ((w->stamp[q]>>32)==w->gen)
            {
              for (uint32_t j=0; j<view->visCount; j++)
              {
                if ((view->vis[j]>>32)==q) { w->leaves[nLeave++] = (uint32_t) view->vis[j]; view->vis[j] = view->vis[--view->visCount]; break; }
              }
            }
            vis_append(view,((uint64_t) q<<32)|id);
            w->stamp[q] = was|id;
            w->enters[nEnters++] = q;
            if ( (f & GF_HURT) && !(f & GF_HEALTH) ) { w->healthOf[nHealth++] = q; }
          }
        }
        w->sends[nSends++] = k;
      }
    }
    /* chat , horns , shots and health from anyone in view */
    for (uint32_t i=0; i<emitN; i++)
    {
      uint32_t k = emitK[i];
      uint32_t q = gSlot[k];
      if (q==v) { continue; }
      const float dx = gX[k]-vx , dy = gY[k]-vy , d2 = dx*dx+dy*dy;
      if (d2>AOI_KEEP*AOI_KEEP) { continue; }
      if (!stamped) { was = stamp_view(view,w); stamped = 1; }
      if (w->stamp[q]!=(was|gId[k])) { continue; }
      uint8_t f = gFl[k];
      if ( (f & GF_CHAT) && (d2<=AOI*AOI) ) { w->chatFrom[nChat++] = q; }
      if ( (f & GF_HORN) && (d2<=AOI*AOI) ) { w->hornFrom[nHorn++] = ids[q]; }
      if ( (f & GF_SHOT) && (d2<=AOI*AOI) ) { w->shotFrom[nShot++] = q; }
      if (f & GF_HEALTH) { w->healthOf[nHealth++] = q; }
    }
  }
  if (players[v].chatIdx>=0) { w->chatFrom[nChat++] = v; }
  if (players[v].hornTick==tick+1) { w->hornFrom[nHorn++] = ids[v]; }
  if (players[v].shotTick==tick+1) { w->shotFrom[nShot++] = v; }
  if (players[v].healthTick==tick+1) { w->healthOf[nHealth++] = v; }

  struct buf * ev = &view->ev;
  if (bcast.len) { buf_bytes(ev,bcast.p,bcast.len); }

  /* LEAVE before INFO , so a slot that changed hands is gone before its new player arrives */
  for (uint32_t i=0; i<nLeave; )
  {
    uint32_t n = nLeave-i;
    if (n>LEAVE_MAX_IDS) { n = LEAVE_MAX_IDS; }
    uint32_t at = frame_begin(ev,S_LEAVE);
    buf_u32(ev,tick);
    buf_u16(ev,(uint16_t) n);
    for (uint32_t j=0; j<n; j++) { buf_u32(ev,w->leaves[i+j]); }
    frame_end(ev,at);
    i += n;
  }

  /* INFO before a player's first record ( reliable , so it is released before this tick's STATE ) */
  for (uint32_t i=0; i<nEnters; i++)
  {
    uint32_t q = w->enters[i];
    uint32_t a = frame_begin(ev,S_INFO);
    buf_u32(ev,ids[q]);
    buf_str(ev,players[q].name,players[q].nameLen);
    frame_end(ev,a);
  }

  for (uint32_t i=0; i<nChat; i++)
  {
    uint32_t q = w->chatFrom[i];
    const int32_t c = players[q].chatIdx;
    uint32_t a = frame_begin(ev,S_CHAT);
    buf_u32(ev,ids[q]);
    buf_str(ev,chats[c].text,chats[c].len);
    frame_end(ev,a);
  }

  for (uint32_t i=0; i<nHorn; i++)
  {
    uint32_t a = frame_begin(ev,S_HORN);
    buf_u32(ev,w->hornFrom[i]);
    frame_end(ev,a);
  }

  for (uint32_t i=0; i<nHealth; i++)
  {
    const uint32_t q = w->healthOf[i];
    const struct player * p = &players[q];
    const int now = (p->healthTick==tick+1);
    uint32_t a = frame_begin(ev,S_HEALTH);
    buf_u32(ev,ids[q]);
    buf_u8(ev,p->hp);
    buf_u8(ev,now ? p->healthWhat : HEALTH_NOW);
    buf_u32(ev,now ? p->healthBy : 0);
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
  /* the police cars around this player ( not players : the game's own , so after STATE , before TICK_END ) */
  if (copN)
  {
    uint32_t at = 0 , n = 0;
    for (uint32_t i=0; i<copN; i++)
    {
      const float dx = copX[i]-vx , dy = copY[i]-vy;
      if (dx*dx+dy*dy>COP_VIEW*COP_VIEW) { continue; }
      if (n==0) { at = frame_begin(un,S_COPS); buf_u8(un,0); }
      buf_bytes(un,copRec[i],11);
      buf_u8(un,(uint8_t) (copRec[i][11] | ((copAfter[i]==v) ? COP_YOURS : 0)));
      n++;
    }
    if (n) { un->p[at+3] = (uint8_t) n; frame_end(un,at); }
  }
  /* the armoured van : every tick near it , twice a second anywhere ( for the minimap ) */
  if (vanShown)
  {
    const float dx = van.x-vx , dy = van.y-vy;
    if ( (dx*dx+dy*dy<=VAN_VIEW*VAN_VIEW) || (tick%10==0) )
    {
      uint32_t at = frame_begin(un,S_VANPOS);
      buf_bytes(un,vanRec,11);
      frame_end(un,at);
    }
  }
  /* shots ( to be seen and heard , so a lost one is no loss ) , ammo crates and rockets */
  for (uint32_t i=0; i<nShot; i++)
  {
    const uint32_t q = w->shotFrom[i];
    uint32_t a = frame_begin(un,S_SHOT);
    buf_u32(un,ids[q]);
    buf_u8(un,players[q].shotWeapon);
    buf_f32(un,xs[q]);
    buf_f32(un,ys[q]);
    buf_f32(un,players[q].shotX);
    buf_f32(un,players[q].shotY);
    frame_end(un,a);
  }
  if (ordN)
  {
    uint32_t at = 0 , n = 0;
    for (uint32_t i=0; i<ordN; i++)
    {
      const float dx = ordX[i]-vx , dy = ordY[i]-vy;
      if (dx*dx+dy*dy>ORD_VIEW*ORD_VIEW) { continue; }
      if (n==0) { at = frame_begin(un,S_ORDNANCE); buf_u8(un,0); }
      buf_bytes(un,ordRec[i],11);
      n++;
    }
    if (n) { un->p[at+3] = (uint8_t) n; frame_end(un,at); }
  }
  uint32_t a = frame_begin(un,S_TICK_END);
  buf_u32(un,tick);
  buf_u32(un,moveSeq[v]);
  buf_f32(un,vx);
  buf_f32(un,vy);
  buf_u8(un,flags[v]);
  buf_u8(un,layers[v]);
  frame_end(un,a);

  const int64_t tBuilt = now_ns();
  const uint64_t sent0 = tx_send_ns(w->tx);
  w->bytes += tx_client(w->tx,sessOf[v],ev->p,ev->len,un->p,un->len,tick);
  w->scanNs += (uint64_t) (tBuilt-tStart);
  w->packNs += (uint64_t) (now_ns()-tBuilt) - (tx_send_ns(w->tx)-sent0);   /* sendmmsg is counted on its own */
  ev->len = 0;
  un->len = 0;
}

/* The worker pool. The tick thread hands out viewers in chunks through one atomic counter and works on
 * them itself too. Viewers go out in the grid's order , so a chunk is players standing near each other , who
 * scan the same rows of cells while they are still in this core's cache ; each worker sends what it built before it reports back , so when the fan-out returns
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
    for (uint32_t k=start; k<end; k++) { build_view(gSlot[k],w); }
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
  jobEnd = cellStart[GRID*GRID];          /* everyone alive , in grid order : neighbours read the same cells */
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
  s.busts = statBusts;
  s.cars = statCars;
  s.runs = statRuns;
  s.driving = statDriving;
  s.copBusts = statCopBusts;
  s.chases = statChases;
  s.cops = statCops;
  s.sprays = statSprays;
  s.tips = statTips;
  s.bounties = statBounties;
  s.races = statRaces;
  s.racers = statRacers;
  s.shots = statShots;
  s.knockouts = statKnockouts;
  s.cratesTaken = statCrates;
  s.guns = statGuns;
  s.vans = statVans;
  s.vansCracked = statVansCracked;
  s.stashed = statStashed;
  s.jacks = statJacks;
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
  runRng = rng ^ 0x5DEECE66DULL;
  copRng = rng ^ 0x9E3779B97F4A7C15ULL;
  shops_init();
  gunRng = rng ^ 0xA24BAED4963EE407ULL;
  for (uint32_t i=0; i<MAX_CRATES; i++) { crate_place(&crates[i]); }
  raceRng = rng ^ 0xC2B2AE3D27D4EB4FULL;
  raceDist = (uint16_t *) malloc(sizeof(uint16_t)*GRID*GRID);
  raceQueue = (uint32_t *) malloc(sizeof(uint32_t)*GRID*GRID);
  vanDist = (uint16_t *) malloc(sizeof(uint16_t)*GRID*GRID);
  vanRng = rng ^ 0x165667B19E3779F9ULL;
  lockups_init();
  vanNextAt = vanFirstSecs*TICK_HZ;

  if (workers<1) { workers=1; }
  nWorkers = workers;
  checkVis = (getenv("STARFALL_CHECKVIS")!=0) && (atoi(getenv("STARFALL_CHECKVIS"))!=0);
  wctxs = (struct wctx *) calloc(nWorkers,sizeof(struct wctx));
  if (wctxs==0) { fprintf(stderr,"starfall: out of memory\n"); return 1; }
  for (unsigned int i=0; i<nWorkers; i++)
  {
    struct wctx * w = &wctxs[i];
    w->stamp    = (uint64_t *) calloc(MAX_SLOTS,sizeof(uint64_t));
    w->sends    = (uint32_t *) malloc(sizeof(uint32_t)*MAX_SLOTS);
    w->enters   = (uint32_t *) malloc(sizeof(uint32_t)*MAX_SLOTS);
    w->leaves   = (uint32_t *) malloc(sizeof(uint32_t)*MAX_SLOTS);
    w->chatFrom = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+1));
    w->hornFrom = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+1));
    w->shotFrom = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+1));
    w->healthOf = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+1));
    w->candK    = (uint32_t *) malloc(sizeof(uint32_t)*(MAX_SLOTS+SIMD_SLACK));
    w->candD2   = (float *) malloc(sizeof(float)*(MAX_SLOTS+SIMD_SLACK));
    w->tx       = tx_new();
    if ( (!w->stamp) || (!w->sends) || (!w->enters) || (!w->leaves) || (!w->chatFrom) || (!w->hornFrom) || (!w->shotFrom) || (!w->healthOf) || (!w->candK) || (!w->candD2) ) { fprintf(stderr,"starfall: out of memory\n"); return 1; }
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

  fprintf(stderr,"starfall: the city is up , hotspot seed %llu , the job at %.1f,%.1f , %u fan-out threads , %s batch kernels\n",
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
    move_job();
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
      /* where the fan-out's time went , summed over the workers , per tick ( wall clock , so a worker preempted
       * mid-viewer counts the wait ; the send is also given as the CPU the workers used in it ) */
      uint64_t scan = 0 , pack = 0 , send = 0 , sendCpu = 0;
      for (unsigned int i=0; i<nWorkers; i++)
      {
        scan += wctxs[i].scanNs; pack += wctxs[i].packNs; send += tx_take_send_ns(wctxs[i].tx); sendCpu += tx_take_send_cpu_ns(wctxs[i].tx);
        wctxs[i].scanNs = wctxs[i].packNs = 0;
      }
      double per = (ticksInReport>0) ? 1e6 * ticksInReport : 1.0;
      char visNote[64] = "";
      if (checkVis) { snprintf(visNote,sizeof(visNote)," | view misses %llu",(unsigned long long) atomic_load(&visMisses)); }
      fprintf(stderr,"tick %u | online %u | avg tick %.2fms ( fan-out %.2fms : scan %.2f pack %.2f send %.2f ( cpu %.2f ) ms ) | worst %.2fms | late %u | out %.1f MB/s ( %.0f B/player/s ) | conns +%llu -%llu | slow-kicks %llu | tx-drops %llu%s\n",
              tick,online,lastAvgTick,lastAvgFan,(double) scan/per,(double) pack/per,(double) send/per,(double) sendCpu/per,worst,late,mbps,lastBpp,
              (unsigned long long) atomic_load(&netStats.accepted),(unsigned long long) atomic_load(&netStats.closed),
              (unsigned long long) atomic_load(&netStats.slowKicks),(unsigned long long) atomic_load(&netStats.txDrops),visNote);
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
