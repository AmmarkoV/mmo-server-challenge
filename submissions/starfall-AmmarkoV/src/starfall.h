/*
 * Starfall : an MMO server for the MMO Server Challenge, in C, with AmmarServer on the side. The game it runs
 * is "Out on Parole Online" : the city of Out on Parole ( https://github.com/shaydex-codes/outonparole , by
 * shaydex , fetched at a pinned commit by build.sh ) , shared by everyone.
 *
 * Everything the parts of the server share lives here :
 *   net.c      the UDP transport ( handshake , sessions , the two lanes , sendmmsg + UDP GSO )
 *   game.c     the world , the tick loop , and the fan-out of every player's view
 *   terrain.c  the core terrain map : the city's streets and solid buildings
 *   ws.c       the WebSocket endpoint , for browsers : the same frames as UDP , over TCP
 *   http.c     AmmarServer in API mode : the browser client's files , a spectator page and live JSON
 *
 * Wire format : docs/PROTOCOL.md and docs/CORE.md of the challenge ( v1 , frozen ). Little-endian everywhere ,
 * which is also what x86-64 and arm64 are , so values are copied with memcpy and never byte-swapped.
 */
#ifndef STARFALL_H_INCLUDED
#define STARFALL_H_INCLUDED

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <netinet/in.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
 #error "Starfall writes its little-endian wire format with memcpy , so it needs a little-endian machine"
#endif

/* ------------------------------------------------------------------ the core contract ( data/core.json ) */
#define WORLD_SIZE      10000.0f
#define TICK_HZ         20
#define TICK_NS         50000000LL
#define STEP            5.0f            /* 100 units/s at 20 Hz */
#define AOI             150.0f          /* everyone within this is in view          */
#define AOI_KEEP        155.0f          /* nobody beyond this may be described      */
#define NEAR            50.0f           /* within this : a record every tick         */
#define FAR_EVERY       4               /* beyond NEAR : a record every 4th tick     */
#define HOTSPOT_EVERY   1200            /* ticks per hotspot period                   */
#define HOTSPOT_RADIUS  200.0f
#define HOTSPOT_MARGIN  500.0
#define HOTSPOT_JUMP    3000.0
#define USE_COOLDOWN    20              /* ticks */
#define NAME_MAX_BYTES  16

/* The spatial grid : 25-unit cells , the same as the core terrain map's */
#define CELL            25.0f
#define GRID            400

/* ------------------------------------------------------------------ the UDP transport ( docs/PROTOCOL.md ) */
#define K_HELLO         1
#define K_CHALLENGE     2
#define K_CONNECT       3
#define K_ACCEPT        4
#define K_DATA          5
#define K_BYE           6

#define DGRAM_MAX       1400
#define REL_MAX         1300
#define DATA_HDR        21
#define NSEG_AT         18
#define REL_HDR         6
#define HELLO_MIN       32
#define NPORTS_DEFAULT  16
#define MAX_PORTS       64

/* ------------------------------------------------------------------ core opcodes */
#define C_HELLO         0x01
#define C_MOVE          0x02
#define C_USE           0x03
#define C_LAYER         0x04

#define S_WELCOME       0x81
#define S_STATE         0x82
#define S_LEAVE         0x83
#define S_INFO          0x84
#define S_RESULT        0x85
#define S_HOTSPOT       0x86
#define S_TICK_END      0x87
#define S_REJECT        0x88

#define R_TOO_SOON      15
#define R_LAYER         16
#define R_LAYER_LOCKED  17

#define STATE_RECORD    13
#define STATE_HDR       9               /* u16 len , u8 op , u32 tick , u16 n */
#define LEAVE_MAX_IDS   300             /* one LEAVE frame fits a reliable message */

/* ------------------------------------------------------------------ the game's extensions ( 0xA0 - 0xFF ) */
#define EXT_FIRST       0xA0
#define C_CHAT          0xA8            /* str text : 1..120 bytes , at most one per 2 s                */
#define C_BUY           0xAA            /* u8 car ( 1..8 ) : buy it with cash , which unlocks layer 1   */
#define C_HORN          0xAB            /* ( empty ) : sound your horn , at most twice a second , in a car */
#define C_RUN           0xAC            /* u8 1 take one of Dale's runs ( in a car ) , 0 call it off      */
#define C_TIP           0xB0            /* u32 id : tip the police off about a player near you with stars  */
#define C_RACE          0xB4            /* u8 1 enter the street race ( at its start line , in a car ) , 0 pull out */

#define C_SHOOT         0xB7            /* u8 zoomed , f32 angle , u32 seenTick : one shot ( or swing )       */
#define C_WEAPON        0xB8            /* u8 weapon : take it in hand ( 0 = fists )                           */
#define C_RELOAD        0xB9            /* ( empty )                                                           */
#define C_ARMS          0xBA            /* u8 weapon : buy it ( once : ammunition is never sold )              */
#define S_ARMS          0xBB            /* u8 weapon , u8 owned , u8 reloadTicks , u8 why , 7 x ( u8 mag , u8 spare ) : to the player */
#define S_HEALTH        0xBC            /* u32 id , u8 hp , u8 what , u32 by : to everyone who has id in view   */
#define S_SHOT          0xBD            /* u32 id , u8 weapon , f32 x , f32 y , f32 ex , f32 ey : to everyone near the shooter */
#define S_ORDNANCE      0xBE            /* u8 n , n x ( u8 kind , u16 id , f32 x , f32 y ) : ammo crates , rockets and dropped cash near you */

/* the armoured van , and the lockups */
#define S_VAN           0xBF            /* u8 state , u32 van , f32 fromX , f32 fromY , f32 toX , f32 toY , u16 hpMax , u32 loot ,
                                         * u32 dueTick , u32 departTick , u32 by , str name : to everyone , and on join while
                                         * it's out ( loading till departTick , shut tight )                                  */
#define S_VANPOS        0xC0            /* f32 x , f32 y , u8 heading , u16 hp : unreliable , every tick within 450 , twice a
                                         * second further off ( after STATE , before TICK_END )                              */
#define C_STASH         0xC1            /* u8 1 put all your cash in the lockup , 0 take it all out                       */
#define S_STASH         0xC2            /* u32 stashed , u32 moved , u8 why : to the player                               */
#define S_LOCKUPS       0xC3            /* u8 n , n x ( f32 x , f32 y ) : the lockups , once , on join                    */
#define VAN_OUT         1               /* S_VAN states : loading at ( fromX , fromY ) , then on its way to ( toX , toY )   */
#define VAN_CRACKED     2               /* by `by` ( name ) : the cash is on the street                                    */
#define VAN_SAFE        3               /* it got there : nobody gets anything                                             */
#define VAN_GONE        0               /* the wreck is towed away                                                         */
#define STASH_IN        1               /* S_STASH why : put in                                                            */
#define STASH_OUT       2               /* taken out                                                                       */
#define STASH_DALE      3               /* Dale took what your cash didn't cover out of it                                 */
#define STASH_JOIN      0
#define STASH_NOT_HERE  1               /* REJECT( C_STASH , reason ) : not at a lockup                                    */
#define STASH_HOT       2               /* not with a star on you : the lockup's no good if they follow you there          */
#define STASH_NOTHING   3               /* nothing to move                                                                 */
#define ORD_HOTCASH     4               /* S_ORDNANCE kind : a bag out of the van ( a dye pack : heat when you take it )   */
#define FEED_VAN_CRACKED 6              /* somebody cracked the van : extra = the cash in it ( in tens )                    */
#define FEED_VAN_SAFE   7               /* the van got there : id 0                                                        */
#define WALLET_STASH    14              /* cash into or out of the lockup                                                  */

/* carjacking */
#define C_JACK          0xC4            /* u32 id : pull them out of their car and drive off in it ( on foot , on the road ,
                                         * within 24 of a car going 50 units/s or less )                                     */
#define S_JACK          0xC5            /* u8 what , u32 id , u8 carNow , u8 carBefore : to both of them                    */
#define JACK_TOOK       1               /* S_JACK what : you pulled id out and drove off in their car                         */
#define JACK_LOST       2               /* id pulled you out : they left you carNow ( theirs , or nothing )                  */
#define JACK_NOT_FOOT   1               /* REJECT( C_JACK , reason ) : you're in a car , or knocked out                       */
#define JACK_NOT_NEAR   2               /* nobody in a car within reach                                                       */
#define JACK_TOO_FAST   3               /* they're moving too fast to get a door open                                         */
#define JACK_NOT_ROAD   4               /* stand on the road beside it                                                        */
#define JACK_NOT_NOW    5               /* they were just jacked or just arrived , or you jacked a car a moment ago          */
#define FEED_JACK       8               /* somebody jacked a car : extra = the car                                            */
#define WALLET_JACK     15              /* a carjacking changed your car ( and heat )                                         */

#define WEAPONS         7              /* 0 fists , 1 pistol , 2 SMG , 3 shotgun , 4 rifle , 5 sniper , 6 launcher */
#define HP_MAX          100
#define HEALTH_HURT     1               /* S_HEALTH what : hit by `by`                                  */
#define HEALTH_DOWN     2               /* knocked out by `by` : hp is full again , protected a while   */
#define HEALTH_NOW      0               /* how it stands ( coming into view , or healing )              */
#define ARMS_JOIN       0               /* S_ARMS why */
#define ARMS_BOUGHT     1
#define ARMS_FIRED      2
#define ARMS_RELOAD     3               /* reloading ( reloadTicks to go ) , or done ( 0 )              */
#define ARMS_SWITCH     4
#define ARMS_CRATE      5               /* rounds out of a crate                                        */
#define ARMS_LOOT       6               /* rounds off somebody you knocked out , or lost to them        */
#define ARMS_NO_SUCH    1               /* REJECT( C_ARMS , reason ) */
#define ARMS_NO_CASH    2
#define ARMS_OWNED      3
#define SHOOT_IN_CAR    1               /* REJECT( C_SHOOT , reason ) */
#define SHOOT_DOWN      2
#define SHOOT_EMPTY     3
#define ORD_CRATE       1
#define ORD_ROCKET      2
#define ORD_CASH        3
#define WALLET_GUN      11              /* bought a weapon */
#define WALLET_KO       12              /* knocked somebody out , or got knocked out */
#define WALLET_PICKUP   13              /* picked dropped cash up */
#define FEED_KNOCKOUT   5               /* somebody lost a lot to a knockout : extra = the cash */

#define S_CHAT          0xA3            /* u32 fromId , str text : to everyone within 150 of the speaker  */
#define S_FEED          0xA4            /* u8 type , u32 id , str name , u16 extra : to everyone          */
#define S_BOARD         0xA5            /* u8 n , n x ( u32 id , u64 balance , str name ) : every 5 s     */
#define S_WALLET        0xA6            /* u32 cash , u16 heat , u8 car , u8 why : to the player , on change */
#define S_RUN           0xA7            /* u8 state , f32 x , f32 y , u32 dueTick , u32 pay : to the player   */
#define S_HORN          0xA9            /* u32 id : to everyone within 150 of a horn                         */
#define S_COPS          0xAD            /* u8 n , n x ( u16 id , f32 x , f32 y , u8 heading , u8 state ) : police
                                           cars within COP_VIEW , every tick , unreliable ( before TICK_END ) */
#define S_CHASE         0xAE            /* u8 what , u8 cops , u8 seen , u8 secondsLeft : to the player chased */
#define S_SHOPS         0xB1            /* u8 n , n x ( f32 x0 , f32 y0 , f32 x1 , f32 y1 , u8 vertical ) : the
                                           body shops , once , on join                                     */
#define S_SHOP          0xB2            /* u8 result , u32 cost : to a driver who pulls into a body shop   */
#define S_TIP           0xB3            /* u8 what , u32 id , u32 amount : tip-offs and bounties           */
#define S_RACE          0xB5            /* the street race , to everyone : u8 state , u32 race , u32 startTick ,
                                         * u32 endTick , u16 fee , u16 purse , u8 entrants , u8 n , n x ( f32 x ,
                                         * f32 y ) ( the start line , the checkpoints , the finish ) , u8 m ,
                                         * m x ( u32 id , u32 ticks , u32 prize , str name ) ( the results , when over ) */
#define S_RACER         0xB6            /* u8 what , u8 next , u8 place , u32 ticks , u32 amount : to a racer */

#define SHOP_DONE       1               /* resprayed : the heat is gone ( and any chase with it )      */
#define SHOP_BROKE      2               /* not enough cash for it                                      */
#define SHOP_WATCHED    3               /* not with the police watching                                */
#define SHOP_CLEAN      4               /* no heat to lose                                             */
#define TIP_SNITCHED    1               /* S_TIP : somebody ( id ) called the police on you            */
#define TIP_TAKEN       2               /* your tip about id went in                                   */
#define TIP_BOUNTY      3               /* the police picked id up : amount is yours                   */
#define TIP_NOT_HERE    1               /* REJECT( C_TIP , reason ) : nobody by that id near you       */
#define TIP_CLEAN       2               /* they have no stars : nothing to tell                        */
#define TIP_TOO_SOON    3               /* one tip every 20 s                                          */
#define RACE_OPEN       1               /* S_RACE states : announced , taking entries at the start line */
#define RACE_ON         2               /* started : the racers are out                                */
#define RACE_OVER       3               /* finished : the results ( and nobody turning up is a result ) */
#define RACER_ENTERED   1               /* S_RACER : you're in , the fee is paid                       */
#define RACER_WITHDRAWN 2               /* you pulled out before the start : fee back                  */
#define RACER_GO        3               /* the start : go for checkpoint next                          */
#define RACER_CHECKPOINT 4              /* through one : next is the one after ( ticks since the start ) */
#define RACER_FINISHED  5               /* over the line : place , ticks                               */
#define RACER_DNF       6               /* out of the car , or out of time                             */
#define RACER_SCRATCHED 7               /* not at the start line in a car when it went : fee back      */
#define RACER_PRIZE     8               /* amount is yours                                             */
#define RACE_CLOSED     1               /* REJECT( C_RACE , reason ) : no race taking entries          */
#define RACE_NOT_HERE   2               /* not in a car at the start line                              */
#define RACE_BROKE      3               /* not enough cash for the fee                                 */
#define RACE_FULL       4               /* every place is taken                                        */

#define CHASE_ON        1               /* S_CHASE : the police are after you ( every half second )    */
#define CHASE_LOST      2               /* you lost them                                                */
#define CHASE_BUSTED    3               /* a cop got you                                                */
#define COP_CHASING     1               /* S_COPS state : after somebody ...                            */
#define COP_LEAVING     2               /* ... or done , driving off                                    */
#define COP_YOURS       0x80            /* ... and that somebody is you                                 */

#define RUN_OFF         0               /* S_RUN states : called off ( or none )                       */
#define RUN_ON          1               /* taken : get to ( x , y ) in a car by dueTick , for pay      */
#define RUN_DONE        2               /* delivered : pay is in the wallet                            */
#define RUN_LATE        3               /* the clock ran out                                           */
#define RUN_NOT_DRIVING 1               /* REJECT( C_RUN , reason ) : runs are taken in a car          */

#define FEED_JACKPOT    1               /* a bag of cash ( the mythic outcome )                      */
#define FEED_WHEELS     2               /* someone bought a car : extra = the car                     */
#define FEED_JOB        3               /* the job ( the core hotspot ) moved : id 0                  */
#define FEED_PICKED_UP  4               /* the police got someone : extra = the cash they lost         */

#define WALLET_JOIN     0
#define WALLET_HUSTLE   1
#define WALLET_BUY      2
#define WALLET_BUSTED   3
#define WALLET_RUN      4
#define WALLET_COPS     5               /* busted by the police */
#define WALLET_SPRAY    6               /* paid a body shop */
#define WALLET_BOUNTY   7               /* a bounty for a tip-off */
#define WALLET_TIPPED   8               /* somebody's tip-off put heat on you */
#define WALLET_RACE     9               /* a race fee paid , or back */
#define WALLET_PRIZE    10              /* prize money from a race */

#define BUY_NO_SUCH_CAR 1               /* REJECT( C_BUY , reason ) */
#define BUY_NO_CASH     2

/* The flags byte of STATE and TICK_END ( the core leaves it to the game ) :
 *   bits 0-2  on foot : the jacket colour ( from the player's id ) ; driving : the car ( model - 1 )
 *   bit  3    hustling right now ( for 10 ticks after a USE )
 *   bits 4-6  0-5 the heat ( wanted stars ) , 6 just got busted ( 3 s ) , 7 a big score ( 3 s )
 *   bit  7    driving ( on layer 1 )                                                              */
#define FLAG_HUSTLING   0x08
#define FLAG_DRIVING    0x80
#define MARK_BUSTED     6
#define MARK_SCORE      7

#define LAYER_FOOT      0
#define LAYER_CAR       1
#define CAR_MODELS      8

/* ------------------------------------------------------------------ server limits */
#define MAX_SLOTS       65536           /* players online at once                                       */
#define MAX_BACKLOG     (512*1024)      /* unacked reliable bytes before a client is dropped            */
#define MAX_MSGS_TICK   256             /* frames a client may send per tick                            */
#define MAX_BYTES_TICK  (256*1024)
#define IDLE_TIMEOUT_NS (5LL*1000000000LL)
#define RESEND_TICKS    5               /* resend an unacked reliable message after this many ticks     */
#define OOO_MAX         64              /* out-of-order reliable messages held per client               */

/* ------------------------------------------------------------------ little-endian writers */
struct buf
{
  uint8_t * p;
  uint32_t len;
  uint32_t cap;
};

void buf_grow(struct buf * b,uint32_t need);

static inline void buf_need(struct buf * b,uint32_t more)
{
  if (b->len + more > b->cap) { buf_grow(b,b->len + more); }
}
static inline void buf_u8 (struct buf * b,uint8_t v)  { buf_need(b,1); b->p[b->len++]=v; }
static inline void buf_u16(struct buf * b,uint16_t v) { buf_need(b,2); memcpy(b->p+b->len,&v,2); b->len+=2; }
static inline void buf_u32(struct buf * b,uint32_t v) { buf_need(b,4); memcpy(b->p+b->len,&v,4); b->len+=4; }
static inline void buf_u64(struct buf * b,uint64_t v) { buf_need(b,8); memcpy(b->p+b->len,&v,8); b->len+=8; }
static inline void buf_f32(struct buf * b,float v)    { buf_need(b,4); memcpy(b->p+b->len,&v,4); b->len+=4; }
static inline void buf_bytes(struct buf * b,const void * v,uint32_t n) { buf_need(b,n); memcpy(b->p+b->len,v,n); b->len+=n; }
static inline void buf_str(struct buf * b,const char * s,uint8_t n) { buf_u8(b,n); buf_bytes(b,s,n); }

/* A frame is u16 len ( bytes after it ) , u8 op , payload : begin it , write the payload , end it. */
static inline uint32_t frame_begin(struct buf * b,uint8_t op) { uint32_t at=b->len; buf_need(b,3); b->p[at]=0; b->p[at+1]=0; b->p[at+2]=op; b->len+=3; return at; }
static inline void frame_end(struct buf * b,uint32_t at) { uint16_t n=(uint16_t)(b->len-at-2); memcpy(b->p+at,&n,2); }

static inline uint16_t rd_u16(const uint8_t * p) { uint16_t v; memcpy(&v,p,2); return v; }
static inline uint32_t rd_u32(const uint8_t * p) { uint32_t v; memcpy(&v,p,4); return v; }
static inline uint64_t rd_u64(const uint8_t * p) { uint64_t v; memcpy(&v,p,8); return v; }
static inline float    rd_f32(const uint8_t * p) { float v;    memcpy(&v,p,4); return v; }
static inline void wr_u16(uint8_t * p,uint16_t v) { memcpy(p,&v,2); }
static inline void wr_u32(uint8_t * p,uint32_t v) { memcpy(p,&v,4); }
static inline void wr_u64(uint8_t * p,uint64_t v) { memcpy(p,&v,8); }

int64_t now_ns(void);
int64_t thread_cpu_ns(void);
extern unsigned int rxThreads,nrxThreads;

/* ------------------------------------------------------------------ sessions ( net.c ) */

/* One reliable message waiting for its ack. */
struct relmsg
{
  uint32_t seq;
  uint32_t sentTick;                    /* REL_NEVER until first sent */
  uint16_t len;
  uint8_t * body;
};
#define REL_NEVER 0xFFFFFFFFu

/* One client's connection. It is created by the receive thread of the port it came in on , which alone
 * owns the receive side ( the fields under "rx" ). The tick thread and the fan-out workers own the send side
 * ( under "tx" ) ; the few things the two sides tell each other are atomics. When the receive thread closes
 * a session it forgets it first and then tells the tick thread , which frees it , so neither side ever
 * holds a pointer to a session the other has freed. */
struct wsconn;
struct session
{
  uint32_t id;                          /* session id in every DATA datagram */
  struct wsconn * ws;                   /* a WebSocket client ( ws.c ) , 0 for UDP ; set once at open */
  uint16_t sock;                        /* index of the port it talks to     */
  struct sockaddr_in addr;

  /* rx : receive thread only */
  uint64_t nonce;
  uint64_t addrKey;
  int64_t lastRx;
  uint32_t recvNext;                    /* next reliable seq expected from the client */
  uint32_t rateTick,rateMsgs,rateBytes;
  uint32_t ooCount;
  struct { uint32_t seq; uint16_t len; uint8_t * body; } oo[OOO_MAX];
  struct session * hashNext;
  uint32_t listIndex;

  /* shared */
  _Atomic uint32_t ackForPeer;          /* = recvNext , published for the DATA header's ack */
  _Atomic uint32_t peerAck;             /* the highest ack the client sent us               */
  _Atomic int kill;                     /* set by anyone , acted on by the receive thread   */

  /* tx : tick thread and fan-out */
  int32_t slot;                         /* player slot , -1 before HELLO */
  uint32_t pendingSince;
  uint32_t nextSeq;
  uint32_t outBytes;
  uint32_t relHead,relCount,relCap;     /* ring of unacked reliable messages */
  struct relmsg * rel;
};

/* What the receive threads tell the tick thread. */
enum
{
  EV_OPEN = 1,                          /* a session was accepted                */
  EV_CLOSE,                             /* a session is gone : free it           */
  EV_HELLO,
  EV_MOVE,
  EV_USE,
  EV_LAYER,
  EV_CHAT,
  EV_BUY,
  EV_HORN,
  EV_RUN,
  EV_TIP,
  EV_RACE,
  EV_SHOOT,
  EV_WEAPON,
  EV_RELOAD,
  EV_ARMS,
  EV_STASH,
  EV_JACK
};

struct event
{
  uint8_t type;
  uint8_t u8;                           /* LAYER's layer , BUY's car , text length */
  struct session * s;
  uint32_t seq;
  float dx,dy;
  char text[124];
};

struct net_stats
{
  _Atomic uint64_t bytesOut,datagramsOut,bytesIn,datagramsIn,txDrops,accepted,closed,slowKicks;
};
extern struct net_stats netStats;
extern _Atomic uint32_t currentTick;

int  net_start(const char * bindAddr,unsigned int port,unsigned int ports);
unsigned int net_ports(void);
/* Move every event the receive threads have queued into *out ( which the caller owns ). */
void net_drain(struct event ** out,uint32_t * count,uint32_t * cap);
void net_free_session(struct session * s);

/* Other transports ( ws.c ) : an inbox of their own , drained with the ports' , and sessions they open , feed
 * with frame streams and close. net_session_frames returns 0 when the client broke the protocol or its rate
 * limits , and the transport should then close it. net_session_gone hands the session to the tick thread ,
 * which frees it ( and its wsconn , through ws_conn_free ) once nothing else can be using it. */
struct rx;
struct rx * net_rx_extra(void);
struct session * net_session_open(struct rx * r,struct wsconn * ws,uint32_t id);
int  net_session_frames(struct rx * r,struct session * s,const uint8_t * d,uint32_t n);
void net_session_gone(struct rx * r,struct session * s);
void net_rx_hand_over(struct rx * r);

/* The WebSocket endpoint ( ws.c ) : ws://host:HTTP_PORT/ws carrying the plain frame stream , the same as the
 * challenge's bridge , so a browser reaches the game without it. AmmarServer answers the upgrade and hands
 * the socket to ws_adopt ( on its own thread ). */
int  ws_start(void);
void ws_adopt(int fd,const char * leftover,unsigned int leftoverLength);
uint32_t ws_send(struct session * s,const uint8_t * rel,uint32_t relLen,const uint8_t * unrel,uint32_t unrelLen);
void ws_conn_free(struct wsconn * c);

/* The send side , used by the fan-out : one per worker thread. */
struct tx;
struct tx * tx_new(void);
/* Queue a client's tick : `rel` holds this tick's new reliable frames , `unrel` the STATE and TICK_END frames.
 * Returns the bytes queued. */
uint32_t tx_client(struct tx * t,struct session * s,const uint8_t * rel,uint32_t relLen,const uint8_t * unrel,uint32_t unrelLen,uint32_t tick);
void tx_flush(struct tx * t);
uint64_t tx_take_send_ns(struct tx * t);
uint64_t tx_take_send_cpu_ns(struct tx * t);
uint64_t tx_send_ns(const struct tx * t);

/* ------------------------------------------------------------------ the terrain map ( terrain.c ) */
#define TERRAIN_PAD 64                  /* spare bytes past the map : the SIMD movement reads 4 at a time */
extern uint8_t terrainCells[GRID*GRID+TERRAIN_PAD];
extern uint8_t roadCells[GRID*GRID];     /* 1 : asphalt ( roads.txt ) , for the police , the van , races , shops and lockups */
extern uint8_t terrainFree,terrainHot;
void terrain_open(void);
int  terrain_load(const char * path);   /* 1 loaded , 0 no such file , -1 a broken file */
int  terrain_load_roads(const char * path); /* the same ; with none , every cell a car may use counts as a road */
int  terrain_hot_at(double x,double y);
void terrain_snap_hotspot(double * x,double * y);
static inline int terrain_allows(uint32_t cell,unsigned layer) { return (layer<4) && ((terrainCells[cell]>>layer) & 1u); }

/* ------------------------------------------------------------------ the world ( game.c ) */
int game_run(uint64_t seed,unsigned int workers);
extern uint32_t gameStartCash;       /* the cash a new player starts with : START_CASH , 0 by default */
extern uint32_t gameDeathDrop;       /* a knockout drops cash/N where they fell : DEATH_DROP , 4 by default */
extern uint32_t raceCountdownSecs;   /* announcement to start of a street race : RACE_COUNTDOWN */
extern uint32_t vanFirstSecs;        /* the server's start to the first armoured van : VAN_FIRST */
extern uint32_t vanLoadSecs;         /* an armoured van's announcement to its pulling out : VAN_LOAD */

/* What the HTTP side shows ( http.c ) : the tick thread publishes it once a second. */
#define DENSITY_GRID 100
#define BOARD_SIZE   10
struct world_snapshot
{
  uint32_t tick,online;
  float hotspotX,hotspotY,hotspotR;
  double avgTickMs,worstTickMs,avgFanoutMs;
  uint32_t lateTicks;
  double mbOutPerSec,bytesPerPlayerPerSec;
  uint64_t uses,mythics,legendaries,busts,cars,runs,copBusts,chases,sprays,tips,bounties,races,racers,shots,knockouts,cratesTaken,guns,vans,vansCracked,stashed,jacks;
  uint32_t driving,cops;
  uint32_t boardCount;
  struct { uint32_t id; uint64_t balance; char name[NAME_MAX_BYTES+1]; } board[BOARD_SIZE];
  uint16_t density[DENSITY_GRID*DENSITY_GRID];
};
void snapshot_publish(const struct world_snapshot * s);
void snapshot_read(struct world_snapshot * s);

int http_start(unsigned int port,const char * webRoot,int webSocket);

#endif
