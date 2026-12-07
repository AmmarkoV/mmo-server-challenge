/*
 * Starfall : an MMO server for the MMO Server Challenge, in C, with AmmarServer on the side.
 *
 * Everything the three parts of the server share lives here :
 *   net.c   the UDP transport ( handshake , sessions , the two lanes , sendmmsg + UDP GSO )
 *   game.c  the world , the tick loop , and the fan-out of every player's view
 *   http.c  AmmarServer in API mode : a spectator page and live JSON about the world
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

/* ------------------------------------------------------------------ Starfall's extensions ( 0xA0 - 0xFF ) */
#define EXT_FIRST       0xA0
#define C_CHAT          0xA8            /* str text : 1..120 bytes , at most one per 2 s                */
#define C_EMOTE         0xA9            /* u8 emote : a little picture over your head for 2 s           */

#define S_CHAT          0xA3            /* u32 fromId , str text : to everyone within 150 of the speaker  */
#define S_FEED          0xA4            /* u8 type , u32 id , str name , u16 outcome : to everyone        */
#define S_BOARD         0xA5            /* u8 n , n x ( u32 id , u64 balance , str name ) : every 5 s     */

#define FEED_MYTHIC     1
#define FEED_STARFALL   3               /* the starfall moved : id 0 */

/* The flags byte of STATE and TICK_END ( the core leaves it to the game ) :
 *   bits 0-2  lantern colour ( chosen from the player's id )
 *   bit  3    foraging right now ( for 10 ticks after a USE )
 *   bits 4-6  emote showing ( 0 = none )                                          */
#define FLAG_FORAGING   0x08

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
struct session
{
  uint32_t id;                          /* session id in every DATA datagram */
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
  EV_EMOTE
};

struct event
{
  uint8_t type;
  uint8_t u8;                           /* LAYER's layer , EMOTE's emote , text length */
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

/* The send side , used by the fan-out : one per worker thread. */
struct tx;
struct tx * tx_new(void);
/* Queue a client's tick : `rel` holds this tick's new reliable frames , `unrel` the STATE and TICK_END frames.
 * Returns the bytes queued. */
uint32_t tx_client(struct tx * t,struct session * s,const uint8_t * rel,uint32_t relLen,const uint8_t * unrel,uint32_t unrelLen,uint32_t tick);
void tx_flush(struct tx * t);
uint64_t tx_take_send_ns(struct tx * t);
uint64_t tx_send_ns(const struct tx * t);

/* ------------------------------------------------------------------ the world ( game.c ) */
int game_run(uint64_t seed,unsigned int workers);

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
  uint64_t uses,mythics,legendaries;
  uint32_t boardCount;
  struct { uint32_t id; uint64_t balance; char name[NAME_MAX_BYTES+1]; } board[BOARD_SIZE];
  uint16_t density[DENSITY_GRID*DENSITY_GRID];
};
void snapshot_publish(const struct world_snapshot * s);
void snapshot_read(struct world_snapshot * s);

int http_start(unsigned int port);

#endif
