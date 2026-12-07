/*
 * The WebSocket endpoint : browsers play over ws://host:HTTP_PORT/ws , on the same port as the page.
 *
 * The messages are the bridge's ( docs/CORE.md -> Browser client ) : binary WebSocket messages carrying the
 * plain frame stream , u16 len , u8 opcode , payload , both ways , any number of frames to a message. So the
 * same page plays through the bridge ( ws://<its host>/ws ) and straight against this server.
 *
 * AmmarServer does the HTTP side : a GET /ws that asks to upgrade is answered 101 on its event loop and the
 * socket handed to ws_adopt ( http.c registers it with AmmServer_SetAPIWebSocketHandler ). ws_adopt only queues
 * it and wakes this module's thread , which owns it from then on : one thread , one epoll set , it unmasks what
 * clients send and feeds the frames to net.c's parser , which turns them into the same events UDP clients make.
 * Nothing in the game knows the difference except the send side : the fan-out worker that built a client's
 * tick hands it to ws_send , which writes it straight to the socket ( one write per client per tick ) and keeps
 * whatever the kernel would not take for this thread to finish when the socket drains. A client that falls
 * MAX_BACKLOG bytes behind is dropped , as a UDP client that stops acking is.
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
#include <sys/eventfd.h>
#include <sys/uio.h>

#define WS_MAX_CONNS     8192
#define WS_MSG_MAX       65536          /* the biggest WebSocket frame a client may send               */
#define WS_IN_MAX        (WS_MSG_MAX*2+65536)   /* raw bytes held unparsed , pipelined leftovers included */

enum { WS_ADOPTED = 0 , WS_OPEN , WS_CLOSED };

struct wsconn
{
  int fd;
  int state;                            /* ws thread only */
  struct session * s;                   /* once upgraded */
  struct wsconn * next , * prev;        /* the ws thread's list of live connections ( adopt queue before ) */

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

static int epfd = -1 , wakeFd = -1;
static struct rx * wsRx = 0;
static unsigned int liveConns = 0;
static struct wsconn * conns = 0;
static pthread_mutex_t adoptLock = PTHREAD_MUTEX_INITIALIZER;
static struct wsconn * adopted = 0;     /* handed over by AmmarServer's thread , not yet taken in */
static uint32_t nextId = 0x40000001u;   /* WebSocket session ids : their own range , odd like UDP's */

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
      if (cap>WS_IN_MAX) { conn_close(c,1009); return; }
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

/* Called on AmmarServer's event loop thread with a socket it has just answered 101 on : queue it for this
 * module's thread , with whatever the client pipelined behind the handshake , and wake it. */
void ws_adopt(int fd,const char * leftover,unsigned int leftoverLength)
{
  struct wsconn * c = (struct wsconn *) calloc(1,sizeof(struct wsconn));
  if (c==0) { close(fd); return; }
  if (leftoverLength>0)
  {
    uint32_t cap = 8192;
    while (cap<leftoverLength+4096) { cap*=2; }
    c->in = (uint8_t *) malloc(cap);
    if (c->in==0) { free(c); close(fd); return; }
    memcpy(c->in,leftover,leftoverLength);
    c->inLen = leftoverLength;
    c->inCap = cap;
  }
  c->fd = fd;
  c->state = WS_ADOPTED;
  pthread_mutex_init(&c->lock,0);

  pthread_mutex_lock(&adoptLock);
  c->next = adopted;
  adopted = c;
  pthread_mutex_unlock(&adoptLock);
  uint64_t one = 1;
  ssize_t w = write(wakeFd,&one,sizeof(one));
  (void) w;
}

/* On this thread : take in every socket ws_adopt queued , give each a session and parse what came with it. */
static void take_adopted(void)
{
  uint64_t n;
  ssize_t r = read(wakeFd,&n,sizeof(n));
  (void) r;
  pthread_mutex_lock(&adoptLock);
  struct wsconn * list = adopted;
  adopted = 0;
  pthread_mutex_unlock(&adoptLock);

  while (list)
  {
    struct wsconn * c = list;
    list = c->next;
    c->next = c->prev = 0;
    if (liveConns>=WS_MAX_CONNS)
    {
      static const uint8_t full[4] = { 0x88 , 2 , 1013>>8 , 1013&0xFF };   /* close : try again later */
      ssize_t w = send(c->fd,full,sizeof(full),MSG_DONTWAIT|MSG_NOSIGNAL);
      (void) w;
      conn_free(c);
      continue;
    }
    struct epoll_event ev = { .events = EPOLLIN|EPOLLRDHUP , .data.ptr = c };
    if (epoll_ctl(epfd,EPOLL_CTL_ADD,c->fd,&ev)!=0) { conn_free(c); continue; }
    c->next = conns;
    if (conns) { conns->prev = c; }
    conns = c;
    liveConns++;
    c->state = WS_OPEN;

    uint32_t id = nextId;
    nextId += 2;
    if (nextId<0x40000001u) { nextId = 0x40000001u; }
    c->s = net_session_open(wsRx,c,id);
    if (c->s==0) { conn_close(c,1011); continue; }
    if (c->inLen>0) { parse_frames(c); }
  }
}

/* Close what the game killed ( a full server , no HELLO in time , too far behind , a failed write ). */
static void sweep(void)
{
  struct wsconn * c = conns;
  while (c)
  {
    struct wsconn * next = c->next;
    if (c->s && atomic_load_explicit(&c->s->kill,memory_order_relaxed))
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
      if (evs[i].data.ptr==0) { take_adopted(); continue; }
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

/* Before AmmarServer starts serving : the thread and the wake-up fd ws_adopt hands sockets over through. */
int ws_start(void)
{
  wsRx = net_rx_extra();
  if (wsRx==0) { fprintf(stderr,"starfall: no inbox left for the WebSocket endpoint\n"); return 0; }
  epfd = epoll_create1(EPOLL_CLOEXEC);
  if (epfd<0) { perror("starfall: epoll"); return 0; }
  wakeFd = eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
  if (wakeFd<0) { perror("starfall: eventfd"); return 0; }
  struct epoll_event ev = { .events = EPOLLIN , .data.ptr = 0 };
  if (epoll_ctl(epfd,EPOLL_CTL_ADD,wakeFd,&ev)!=0) { perror("starfall: epoll_ctl"); return 0; }

  pthread_t th;
  if (pthread_create(&th,0,ws_main,0)!=0) { fprintf(stderr,"starfall: cannot start the WebSocket thread\n"); return 0; }
  pthread_setname_np(th,"ws");
  pthread_detach(th);
  return 1;
}
