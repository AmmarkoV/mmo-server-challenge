/*
 * The WebSocket endpoint : browsers play over ws://host:WS_PORT/ws without the challenge's bridge.
 *
 * The messages are the bridge's ( docs/CORE.md -> Browser client ) : binary WebSocket messages carrying the
 * plain frame stream , u16 len , u8 opcode , payload , both ways , any number of frames to a message. So the
 * same page plays through the bridge ( ws://<its host>/ws ) and straight against this server ; the page finds
 * out which from AmmarServer's /net.json ( http.c ).
 *
 * One thread , one epoll set : it accepts , does the HTTP upgrade , unmasks what clients send and feeds the
 * frames to net.c's parser , which turns them into the same events UDP clients make. Nothing in the game knows
 * the difference except the send side : the fan-out worker that built a client's tick hands it to ws_send ,
 * which writes it straight to the socket ( one write per client per tick ) and keeps whatever the kernel would
 * not take for this thread to finish when the socket drains. A client that falls MAX_BACKLOG bytes behind is
 * dropped , as a UDP client that stops acking is.
 *
 * Lifetimes : a connection is freed here until it has a session ; after that it belongs to the session , and
 * the tick thread frees both ( net_free_session -> ws_conn_free ) when it handles the close , by which time no
 * worker can be writing to it. Closing here only shuts the socket down , so its descriptor cannot be reused
 * under a worker that is still mid-write.
 */
#include "starfall.h"

#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/uio.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <strings.h>

#define WS_MAX_CONNS     8192
#define WS_HANDSHAKE_MAX 8192           /* bytes of HTTP request before the upgrade                    */
#define WS_MSG_MAX       65536          /* the biggest WebSocket frame a client may send               */
#define WS_HANDSHAKE_NS  (5LL*1000000000LL)

enum { WS_HANDSHAKE = 0 , WS_OPEN , WS_CLOSED };

struct wsconn
{
  int fd;
  int state;                            /* ws thread only */
  int64_t since;
  struct session * s;                   /* once upgraded */
  struct wsconn * next , * prev;        /* the ws thread's list of live connections */

  uint8_t * in;                         /* raw bytes read , not yet parsed */
  uint32_t inLen,inCap;
  struct buf stream;                    /* unmasked payload , not yet a whole frame */
  uint8_t curOp;                        /* the opcode a continuation continues */

  pthread_mutex_t lock;                 /* the send side : any worker , and this thread */
  uint8_t * out;
  uint32_t outLen,outSent,outCap;
  int armed;                            /* waiting for EPOLLOUT */
  int broken;                           /* a write failed : nothing more goes out */
};

static int epfd = -1 , lfd = -1;
static struct rx * wsRx = 0;
static unsigned int liveConns = 0 , httpPortForHint = 0;
static struct wsconn * conns = 0;
static uint32_t nextId = 0x40000001u;   /* WebSocket session ids : their own range , odd like UDP's */

/* ------------------------------------------------------------------ SHA-1 and base64 , for the handshake only */
static uint32_t rol(uint32_t v,int b) { return (v<<b)|(v>>(32-b)); }

static void sha1(const uint8_t * msg,size_t len,uint8_t out[20])
{
  uint32_t h[5] = { 0x67452301u , 0xEFCDAB89u , 0x98BADCFEu , 0x10325476u , 0xC3D2E1F0u };
  size_t total = ((len+8)/64+1)*64;
  uint8_t * m = (uint8_t *) calloc(total,1);
  if (m==0) { memset(out,0,20); return; }
  memcpy(m,msg,len);
  m[len] = 0x80;
  uint64_t bits = (uint64_t) len*8;
  for (int i=0; i<8; i++) { m[total-1-i] = (uint8_t) (bits>>(8*i)); }
  for (size_t off=0; off<total; off+=64)
  {
    uint32_t w[80];
    for (int i=0; i<16; i++) { w[i] = (uint32_t) m[off+4*i]<<24 | (uint32_t) m[off+4*i+1]<<16 | (uint32_t) m[off+4*i+2]<<8 | m[off+4*i+3]; }
    for (int i=16; i<80; i++) { w[i] = rol(w[i-3]^w[i-8]^w[i-14]^w[i-16],1); }
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4];
    for (int i=0; i<80; i++)
    {
      uint32_t f,k;
      if (i<20)      { f = (b&c)|((~b)&d);       k = 0x5A827999u; }
      else if (i<40) { f = b^c^d;                k = 0x6ED9EBA1u; }
      else if (i<60) { f = (b&c)|(b&d)|(c&d);    k = 0x8F1BBCDCu; }
      else           { f = b^c^d;                k = 0xCA62C1D6u; }
      uint32_t t = rol(a,5)+f+e+k+w[i];
      e=d; d=c; c=rol(b,30); b=a; a=t;
    }
    h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e;
  }
  free(m);
  for (int i=0; i<5; i++) { out[4*i]=(uint8_t)(h[i]>>24); out[4*i+1]=(uint8_t)(h[i]>>16); out[4*i+2]=(uint8_t)(h[i]>>8); out[4*i+3]=(uint8_t) h[i]; }
}

static void base64(const uint8_t * in,size_t n,char * out)
{
  static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i=0; i<n; i+=3)
  {
    uint32_t v = (uint32_t) in[i]<<16 | (uint32_t) ((i+1<n)?in[i+1]:0)<<8 | ((i+2<n)?in[i+2]:0);
    out[o++] = tab[(v>>18)&63];
    out[o++] = tab[(v>>12)&63];
    out[o++] = (i+1<n) ? tab[(v>>6)&63] : '=';
    out[o++] = (i+2<n) ? tab[v&63] : '=';
  }
  out[o] = 0;
}

/* ------------------------------------------------------------------ the send side ( any thread ) */

/* Under c->lock : queue bytes the socket would not take , and ask for EPOLLOUT. */
static int queue_out(struct wsconn * c,const uint8_t * d,uint32_t n)
{
  if (c->outSent>0 && c->outSent==c->outLen) { c->outSent = c->outLen = 0; }
  if (c->outLen+n>c->outCap)
  {
    if (c->outSent>0)
    {
      memmove(c->out,c->out+c->outSent,c->outLen-c->outSent);
      c->outLen -= c->outSent;
      c->outSent = 0;
    }
    if (c->outLen+n>c->outCap)
    {
      uint32_t cap = (c->outCap<4096) ? 4096 : c->outCap;
      while (cap<c->outLen+n) { cap*=2; }
      uint8_t * p = (uint8_t *) realloc(c->out,cap);
      if (p==0) { return 0; }
      c->out = p;
      c->outCap = cap;
    }
  }
  memcpy(c->out+c->outLen,d,n);
  c->outLen += n;
  if (!c->armed)
  {
    struct epoll_event ev = { .events = EPOLLIN|EPOLLOUT|EPOLLRDHUP , .data.ptr = c };
    epoll_ctl(epfd,EPOLL_CTL_MOD,c->fd,&ev);
    c->armed = 1;
  }
  return 1;
}

/* Under c->lock : write pieces in order , straight to the socket when nothing is waiting ahead of them. */
static int write_out(struct wsconn * c,struct iovec * iov,int n)
{
  if (c->broken) { return 0; }
  size_t total = 0;
  for (int i=0; i<n; i++) { total += iov[i].iov_len; }
  size_t sent = 0;
  if (c->outLen==c->outSent)
  {
    struct msghdr m;
    memset(&m,0,sizeof(m));
    m.msg_iov = iov;
    m.msg_iovlen = (size_t) n;
    ssize_t r = sendmsg(c->fd,&m,MSG_DONTWAIT|MSG_NOSIGNAL);
    if (r<0)
    {
      if ( (errno!=EAGAIN) && (errno!=EWOULDBLOCK) && (errno!=EINTR) ) { c->broken = 1; return 0; }
      r = 0;
    }
    sent = (size_t) r;
  }
  if (sent==total) { return 1; }
  for (int i=0; i<n; i++)
  {
    size_t len = iov[i].iov_len;
    if (sent>=len) { sent -= len; continue; }
    if (!queue_out(c,(const uint8_t *) iov[i].iov_base+sent,(uint32_t) (len-sent))) { c->broken = 1; return 0; }
    sent = 0;
  }
  if (c->outLen-c->outSent>MAX_BACKLOG) { c->broken = 1; return 0; }
  return 1;
}

static uint32_t ws_header(uint8_t * h,uint8_t op,uint64_t len)
{
  h[0] = (uint8_t) (0x80|op);
  if (len<126)        { h[1] = (uint8_t) len; return 2; }
  if (len<65536)      { h[1] = 126; h[2] = (uint8_t) (len>>8); h[3] = (uint8_t) len; return 4; }
  h[1] = 127;
  for (int i=0; i<8; i++) { h[2+i] = (uint8_t) (len>>(56-8*i)); }
  return 10;
}

static void send_control(struct wsconn * c,uint8_t op,const uint8_t * d,uint32_t n)
{
  uint8_t h[10];
  uint32_t hl = ws_header(h,op,n);
  struct iovec iov[2] = { { h , hl } , { (void *) d , n } };
  pthread_mutex_lock(&c->lock);
  write_out(c,iov,n ? 2 : 1);
  pthread_mutex_unlock(&c->lock);
}

uint32_t ws_send(struct session * s,const uint8_t * rel,uint32_t relLen,const uint8_t * unrel,uint32_t unrelLen)
{
  struct wsconn * c = s->ws;
  uint64_t n = (uint64_t) relLen + unrelLen;
  if (n==0) { return 0; }
  uint8_t h[10];
  uint32_t hl = ws_header(h,0x2,n);
  struct iovec iov[3] = { { h , hl } , { (void *) rel , relLen } , { (void *) unrel , unrelLen } };
  pthread_mutex_lock(&c->lock);
  int ok = write_out(c,iov,3);
  pthread_mutex_unlock(&c->lock);
  if (!ok)
  {
    /* gone , or too far behind : the ws thread closes it on its next sweep */
    if (!atomic_exchange_explicit(&s->kill,1,memory_order_relaxed)) { atomic_fetch_add_explicit(&netStats.slowKicks,1,memory_order_relaxed); }
    return 0;
  }
  return (uint32_t) (hl+n);
}

/* ------------------------------------------------------------------ the ws thread */
static void conn_free(struct wsconn * c)
{
  close(c->fd);
  free(c->in);
  free(c->stream.p);
  free(c->out);
  pthread_mutex_destroy(&c->lock);
  free(c);
}

void ws_conn_free(struct wsconn * c) { conn_free(c); }

static void conn_close(struct wsconn * c,uint16_t code)
{
  if (c->state==WS_CLOSED) { return; }
  if ( (c->state==WS_OPEN) && code )
  {
    uint8_t d[2] = { (uint8_t) (code>>8) , (uint8_t) code };
    send_control(c,0x8,d,2);
  }
  epoll_ctl(epfd,EPOLL_CTL_DEL,c->fd,0);
  if (c->prev) { c->prev->next = c->next; } else { conns = c->next; }
  if (c->next) { c->next->prev = c->prev; }
  liveConns--;
  int hadSession = (c->s!=0);
  c->state = WS_CLOSED;
  if (hadSession)
  {
    shutdown(c->fd,SHUT_RDWR);          /* the descriptor stays ours until the tick thread frees it */
    net_session_gone(wsRx,c->s);
  } else
  {
    conn_free(c);
  }
}

/* A request that is not an upgrade : a line of text pointing at the game , then close. */
static void plain_reply(struct wsconn * c,int status,const char * text)
{
  char r[512];
  int n = snprintf(r,sizeof(r),"HTTP/1.1 %d %s\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                   status,(status==200) ? "OK" : (status==426) ? "Upgrade Required" : "Bad Request",strlen(text),text);
  if (n>0) { ssize_t w = send(c->fd,r,(size_t) n,MSG_DONTWAIT|MSG_NOSIGNAL); (void) w; }
  conn_close(c,0);
}

static const char * header_value(const char * req,const char * name,size_t * len)
{
  size_t nl = strlen(name);
  const char * p = strstr(req,"\r\n");
  while (p!=0)
  {
    p += 2;
    if ( (p[0]=='\r') || (p[0]==0) ) { break; }
    if ( (strncasecmp(p,name,nl)==0) && (p[nl]==':') )
    {
      const char * v = p+nl+1;
      while ( (*v==' ') || (*v=='\t') ) { v++; }
      const char * e = strstr(v,"\r\n");
      if (e==0) { return 0; }
      while ( (e>v) && ((e[-1]==' ')||(e[-1]=='\t')) ) { e--; }
      *len = (size_t) (e-v);
      return v;
    }
    p = strstr(p,"\r\n");
  }
  return 0;
}

static int has_token(const char * v,size_t n,const char * token)
{
  size_t tl = strlen(token);
  for (size_t i=0; i+tl<=n; i++)
  {
    if ( (strncasecmp(v+i,token,tl)==0) && ((i==0)||(v[i-1]==' ')||(v[i-1]==',')) && ((i+tl==n)||(v[i+tl]==',')||(v[i+tl]==' ')) ) { return 1; }
  }
  return 0;
}

/* 1 upgraded ( bytes after the request stay in c->in ) , 0 waiting for more , -1 closed */
static int handshake(struct wsconn * c)
{
  uint8_t * end = (uint8_t *) memmem(c->in,c->inLen,"\r\n\r\n",4);
  if (end==0)
  {
    if (c->inLen>=WS_HANDSHAKE_MAX) { plain_reply(c,400,"request too large\n"); return -1; }
    return 0;
  }
  uint32_t reqLen = (uint32_t) (end-c->in)+4;
  char * req = (char *) malloc(reqLen+1);
  if (req==0) { conn_close(c,0); return -1; }
  memcpy(req,c->in,reqLen);
  req[reqLen] = 0;

  char hint[256];
  if (httpPortForHint) { snprintf(hint,sizeof(hint),"This is Out on Parole Online's game socket ( ws://this-host/ws ). The game is served on port %u.\n",httpPortForHint); }
  else { snprintf(hint,sizeof(hint),"This is Out on Parole Online's game socket ( ws://this-host/ws ).\n"); }

  int isGet = (strncmp(req,"GET ",4)==0);
  const char * path = req+4;
  size_t pathLen = strcspn(path," ?");
  int isWs = isGet && (pathLen==3) && (memcmp(path,"/ws",3)==0);
  size_t ul=0,cl=0,kl=0,vl=0;
  const char * up  = header_value(req,"Upgrade",&ul);
  const char * con = header_value(req,"Connection",&cl);
  const char * key = header_value(req,"Sec-WebSocket-Key",&kl);
  const char * ver = header_value(req,"Sec-WebSocket-Version",&vl);
  int upgrade = up && has_token(up,ul,"websocket") && con && has_token(con,cl,"upgrade");

  if ( (!isWs) || (!upgrade) )
  {
    free(req);
    plain_reply(c,isWs ? 426 : (isGet ? 200 : 400),hint);
    return -1;
  }
  if ( (key==0) || (kl==0) || (kl>64) || (ver==0) || (vl!=2) || (memcmp(ver,"13",2)!=0) )
  {
    free(req);
    plain_reply(c,400,"a WebSocket upgrade needs Sec-WebSocket-Key and Sec-WebSocket-Version: 13\n");
    return -1;
  }
  if (liveConns>WS_MAX_CONNS) { free(req); plain_reply(c,400,"the server is full\n"); return -1; }

  char kk[128];
  memcpy(kk,key,kl);
  memcpy(kk+kl,"258EAFA5-E914-47DA-95CA-C5AB0DC85B11",36);
  uint8_t digest[20];
  sha1((const uint8_t *) kk,kl+36,digest);
  char accept[32];
  base64(digest,20,accept);
  free(req);

  char resp[256];
  int rn = snprintf(resp,sizeof(resp),"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",accept);
  struct iovec iov = { resp , (size_t) rn };
  pthread_mutex_lock(&c->lock);
  write_out(c,&iov,1);
  pthread_mutex_unlock(&c->lock);

  memmove(c->in,c->in+reqLen,c->inLen-reqLen);
  c->inLen -= reqLen;
  c->state = WS_OPEN;
  uint32_t id = nextId;
  nextId += 2;
  if (nextId<0x40000001u) { nextId = 0x40000001u; }
  c->s = net_session_open(wsRx,c,id);
  if (c->s==0) { conn_close(c,1011); return -1; }
  return 1;
}

/* Hand the whole frames in c->stream to the game. 0 = the client broke the protocol. */
static int feed_frames(struct wsconn * c)
{
  uint32_t p = 0;
  while (p+2<=c->stream.len)
  {
    uint32_t len = rd_u16(c->stream.p+p);
    if (len==0) { return 0; }
    if (p+2+len>c->stream.len) { break; }
    p += 2+len;
  }
  if (p>0)
  {
    if (!net_session_frames(wsRx,c->s,c->stream.p,p)) { return 0; }
    memmove(c->stream.p,c->stream.p+p,c->stream.len-p);
    c->stream.len -= p;
  }
  return c->stream.len<=WS_MSG_MAX;
}

/* Parse every whole WebSocket frame in c->in. 0 = closed. */
static int parse_frames(struct wsconn * c)
{
  uint32_t p = 0;
  for (;;)
  {
    uint32_t left = c->inLen-p;
    if (left<2) { break; }
    const uint8_t * h = c->in+p;
    int fin = h[0]>>7 , op = h[0]&0x0F , masked = h[1]>>7;
    uint64_t len = h[1]&0x7F;
    uint32_t hl = 2;
    if (h[0]&0x70) { conn_close(c,1002); return 0; }                 /* no extensions were agreed */
    if (len==126) { if (left<4) { break; } len = (uint64_t) h[2]<<8 | h[3]; hl = 4; }
    else if (len==127)
    {
      if (left<10) { break; }
      len = 0;
      for (int i=0; i<8; i++) { len = len<<8 | h[2+i]; }
      hl = 10;
    }
    if (!masked) { conn_close(c,1002); return 0; }                    /* clients must mask */
    if (len>WS_MSG_MAX) { conn_close(c,1009); return 0; }
    if (left<hl+4+len) { break; }
    const uint8_t * mask = h+hl;
    uint8_t * pl = (uint8_t *) h+hl+4;
    for (uint64_t i=0; i<len; i++) { pl[i] ^= mask[i&3]; }
    p += hl+4+(uint32_t) len;

    switch (op)
    {
      case 0x0 :                                                     /* continuation */
      case 0x1 :                                                     /* text : not this protocol , ignored */
      case 0x2 :                                                     /* binary : the frame stream */
      {
        if (op!=0) { c->curOp = (uint8_t) op; }
        if (c->curOp==0x2)
        {
          buf_bytes(&c->stream,pl,(uint32_t) len);
          if (!feed_frames(c)) { conn_close(c,1008); return 0; }
        }
        if (fin) { c->curOp = 0; }
        break;
      }
      case 0x8 : conn_close(c,1000); return 0;                        /* close : answer it and go */
      case 0x9 : if (len<=125) { send_control(c,0xA,pl,(uint32_t) len); } break;   /* ping -> pong */
      case 0xA : break;                                              /* pong */
      default  : conn_close(c,1002); return 0;
    }
  }
  if (p>0)
  {
    memmove(c->in,c->in+p,c->inLen-p);
    c->inLen -= p;
  }
  return 1;
}

static void on_readable(struct wsconn * c)
{
  for (;;)
  {
    if (c->inCap-c->inLen<4096)
    {
      uint32_t cap = (c->inCap==0) ? 8192 : c->inCap*2;
      if (cap>WS_MSG_MAX*2+WS_HANDSHAKE_MAX) { conn_close(c,1009); return; }
      uint8_t * p = (uint8_t *) realloc(c->in,cap);
      if (p==0) { conn_close(c,1011); return; }
      c->in = p;
      c->inCap = cap;
    }
    ssize_t r = recv(c->fd,c->in+c->inLen,c->inCap-c->inLen,MSG_DONTWAIT);
    if (r==0) { conn_close(c,0); return; }
    if (r<0)
    {
      if ( (errno==EAGAIN) || (errno==EWOULDBLOCK) ) { break; }
      if (errno==EINTR) { continue; }
      conn_close(c,0);
      return;
    }
    c->inLen += (uint32_t) r;
    if (c->state==WS_HANDSHAKE)
    {
      int h = handshake(c);
      if (h<0) { return; }
      if (h==0) { continue; }
    }
    if (!parse_frames(c)) { return; }
  }
}

static void on_writable(struct wsconn * c)
{
  pthread_mutex_lock(&c->lock);
  while ( (!c->broken) && (c->outSent<c->outLen) )
  {
    ssize_t r = send(c->fd,c->out+c->outSent,c->outLen-c->outSent,MSG_DONTWAIT|MSG_NOSIGNAL);
    if (r<0)
    {
      if ( (errno==EAGAIN) || (errno==EWOULDBLOCK) ) { break; }
      if (errno==EINTR) { continue; }
      c->broken = 1;
      break;
    }
    c->outSent += (uint32_t) r;
  }
  if ( (c->outSent==c->outLen) && c->armed )
  {
    c->outSent = c->outLen = 0;
    struct epoll_event ev = { .events = EPOLLIN|EPOLLRDHUP , .data.ptr = c };
    epoll_ctl(epfd,EPOLL_CTL_MOD,c->fd,&ev);
    c->armed = 0;
  }
  int broken = c->broken;
  pthread_mutex_unlock(&c->lock);
  if (broken) { conn_close(c,0); }
}

static void on_accept(void)
{
  for (;;)
  {
    int fd = accept4(lfd,0,0,SOCK_NONBLOCK|SOCK_CLOEXEC);
    if (fd<0) { return; }
    if (liveConns>=WS_MAX_CONNS+64) { close(fd); continue; }
    int one = 1;
    setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one));
    setsockopt(fd,SOL_SOCKET,SO_KEEPALIVE,&one,sizeof(one));
    struct wsconn * c = (struct wsconn *) calloc(1,sizeof(struct wsconn));
    if (c==0) { close(fd); continue; }
    c->fd = fd;
    c->state = WS_HANDSHAKE;
    c->since = now_ns();
    pthread_mutex_init(&c->lock,0);
    struct epoll_event ev = { .events = EPOLLIN|EPOLLRDHUP , .data.ptr = c };
    if (epoll_ctl(epfd,EPOLL_CTL_ADD,fd,&ev)!=0) { conn_free(c); continue; }
    c->next = conns;
    if (conns) { conns->prev = c; }
    conns = c;
    liveConns++;
  }
}

/* Close what the game killed ( a full server , no HELLO in time , too far behind , a failed write ) and
 * handshakes that never finished. */
static void sweep(void)
{
  int64_t now = now_ns();
  struct wsconn * c = conns;
  while (c)
  {
    struct wsconn * next = c->next;
    if (c->state==WS_HANDSHAKE) { if (now-c->since>WS_HANDSHAKE_NS) { conn_close(c,0); } }
    else if (c->s && atomic_load_explicit(&c->s->kill,memory_order_relaxed))
    {
      pthread_mutex_lock(&c->lock);
      int broken = c->broken;
      pthread_mutex_unlock(&c->lock);
      conn_close(c,broken ? 0 : 1008);
    }
    c = next;
  }
}

static void * ws_main(void * arg)
{
  (void) arg;
  struct epoll_event evs[256];
  int64_t lastSweep = now_ns();
  for (;;)
  {
    int n = epoll_wait(epfd,evs,256,20);
    for (int i=0; i<n; i++)
    {
      if (evs[i].data.ptr==0) { on_accept(); continue; }
      struct wsconn * c = (struct wsconn *) evs[i].data.ptr;
      if (c->state==WS_CLOSED) { continue; }         /* closed earlier in this batch : still ours until hand_over */
      if (evs[i].events & EPOLLOUT) { on_writable(c); if (c->state==WS_CLOSED) { continue; } }
      if (evs[i].events & (EPOLLIN|EPOLLRDHUP|EPOLLHUP|EPOLLERR)) { on_readable(c); }
    }
    int64_t now = now_ns();
    if (now-lastSweep>=50000000LL) { lastSweep = now; sweep(); }
    /* only now may the tick thread free what this batch closed */
    net_rx_hand_over(wsRx);
  }
  return 0;
}

int ws_start(const char * bindAddr,unsigned int port,unsigned int httpPort)
{
  httpPortForHint = httpPort;
  wsRx = net_rx_extra();
  if (wsRx==0) { fprintf(stderr,"starfall: no inbox left for the WebSocket endpoint\n"); return 0; }
  lfd = socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
  if (lfd<0) { perror("starfall: websocket socket"); return 0; }
  int one = 1;
  setsockopt(lfd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
  struct sockaddr_in a;
  memset(&a,0,sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t) port);
  if (inet_pton(AF_INET,bindAddr,&a.sin_addr)!=1) { fprintf(stderr,"starfall: bad bind address %s\n",bindAddr); return 0; }
  if ( (bind(lfd,(struct sockaddr *) &a,sizeof(a))!=0) || (listen(lfd,1024)!=0) )
  {
    fprintf(stderr,"starfall: cannot listen on tcp %s:%u : %s\n",bindAddr,port,strerror(errno));
    close(lfd);
    lfd = -1;
    return 0;
  }
  epfd = epoll_create1(EPOLL_CLOEXEC);
  if (epfd<0) { perror("starfall: epoll"); return 0; }
  struct epoll_event ev = { .events = EPOLLIN , .data.ptr = 0 };
  epoll_ctl(epfd,EPOLL_CTL_ADD,lfd,&ev);

  pthread_t th;
  if (pthread_create(&th,0,ws_main,0)!=0) { fprintf(stderr,"starfall: cannot start the WebSocket thread\n"); return 0; }
  pthread_setname_np(th,"ws");
  pthread_detach(th);
  return 1;
}
