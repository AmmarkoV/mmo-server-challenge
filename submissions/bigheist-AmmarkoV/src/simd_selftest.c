/*
 * Checks , on the machine that will run the server , that the SIMD kernels in simd.h give bit for bit what
 * their scalar references give. build.sh builds this with the server's own flags and runs it before building
 * the server ; a failure makes it fall back to a narrower instruction set. Exit status 0 = they agree.
 */
#include "simd.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#if SIMD_AVX2
uint32_t simdPackLUT[256][8];
#endif

static uint64_t seed = 0x5eed5eed12345678ULL;
static uint64_t rnd(void)
{
  uint64_t z = (seed += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
static float frand(float lo,float hi) { return lo + (hi-lo) * (float) ((rnd() >> 40) * (1.0/16777216.0)); }

static int same(const void * a,const void * b,size_t n) { return memcmp(a,b,n)==0; }

#define N 2000
static float xs[N],ys[N],dxs[N],dys[N],xs2[N],ys2[N];
static uint32_t c1[N],c2[N];
static uint8_t lay[N+16];
static uint8_t terrain[SIMD_GRID*SIMD_GRID+SIMD_TERRAIN_PAD];
static uint32_t k1[N+SIMD_SLACK],k2[N+SIMD_SLACK];
static float d1[N+SIMD_SLACK],d2[N+SIMD_SLACK];
static uint8_t rec[N][16] __attribute__((aligned(16)));
static uint32_t idx[N];
static uint8_t o1[N*13+16],o2[N*13+16];

int main(void)
{
  simd_init();
  int fails = 0;

  /* movement on a terrain map : a random city of walls ( 0 ) , pavement ( 1 ) and road ( 3 ) , walkers on
   * layers 0 - 2 ( 2 is allowed nowhere ) , some still , some pushed into walls , corners and the world's edges */
  for (int i=0; i<SIMD_GRID*SIMD_GRID; i++)
  {
    uint32_t r = (uint32_t) (rnd() % 100);
    terrain[i] = (r<15) ? 0 : (r<60) ? 1 : 3;
  }
  for (int i=0; i<SIMD_TERRAIN_PAD; i++) { terrain[SIMD_GRID*SIMD_GRID+i] = (uint8_t) rnd(); }   /* junk past the end must not matter */
  for (int round=0; round<300; round++)
  {
    uint32_t n = (uint32_t) (rnd() % N) + 1;
    for (uint32_t i=0; i<n; i++)
    {
      int edge = (int) (rnd() % 10);
      xs[i] = (edge==0) ? 0.0f : (edge==1) ? SIMD_WORLD : (edge==2) ? frand(9990.0f,10000.0f) : (edge==3) ? (float) (rnd() % 401) * SIMD_CELL : frand(0.0f,SIMD_WORLD);
      ys[i] = (edge==4) ? 0.0f : (edge==5) ? frand(0.0f,7.0f) : (edge==6) ? nextafterf((float) (rnd() % 400 + 1) * SIMD_CELL,0.0f) : frand(0.0f,SIMD_WORLD);
      float a = frand(0.0f,6.2831853f);
      float dx = cosf(a) , dy = sinf(a);
      float len = sqrtf(dx*dx + dy*dy);
      int kind = (int) (rnd() % 7);
      if (kind==0) { dx=0.0f; dy=0.0f; len=1.0f; }
      if (kind==1) { dx=1.0f; dy=0.0f; len=1.0f; }
      if (kind==2) { dx=0.0f; dy=-1.0f; len=1.0f; }
      if (kind==3) { dx=-0.0f; dy=1.0f; len=1.0f; }
      dxs[i] = dx/len;
      dys[i] = dy/len;
      uint32_t lr = (uint32_t) (rnd() % 10);
      lay[i] = (uint8_t) ((lr<6) ? 0 : (lr<9) ? 1 : 2);
    }
    memcpy(xs2,xs,sizeof(float)*n);
    memcpy(ys2,ys,sizeof(float)*n);
    for (int step=0; step<60; step++)
    {
      simd_move_terrain(xs,ys,dxs,dys,lay,terrain,n);
      simd_move_terrain_scalar(xs2,ys2,dxs,dys,lay,terrain,n);
      if (step==30) { for (uint32_t i=0; i<n; i++) { float t = dxs[i]; dxs[i] = -dys[i]; dys[i] = t; } }   /* turn , to slide along other walls */
    }
    if ( (!same(xs,xs2,sizeof(float)*n)) || (!same(ys,ys2,sizeof(float)*n)) ) { fprintf(stderr,"simd_move_terrain differs ( n=%u )\n",n); fails++; break; }
  }

  /* cells : random positions , exact cell edges , and the far edge of the world */
  for (int round=0; round<200; round++)
  {
    uint32_t n = (uint32_t) (rnd() % N) + 1;
    for (uint32_t i=0; i<n; i++)
    {
      int kind = (int) (rnd() % 5);
      xs[i] = (kind==0) ? (float) (rnd() % 401) * SIMD_CELL : (kind==1) ? SIMD_WORLD : (kind==2) ? nextafterf((float) (rnd() % 400 + 1) * SIMD_CELL,0.0f) : frand(0.0f,SIMD_WORLD);
      ys[i] = (kind==3) ? 0.0f : frand(0.0f,SIMD_WORLD);
    }
    simd_cells(xs,ys,c1,n);
    simd_cells_scalar(xs,ys,c2,n);
    if (!same(c1,c2,sizeof(uint32_t)*n)) { fprintf(stderr,"simd_cells differs ( n=%u )\n",n); fails++; break; }
  }

  /* the AOI filter : crowds around a viewer , with points exactly on the 155 and 150 boundaries */
  for (int round=0; round<2000; round++)
  {
    float vx = frand(0.0f,SIMD_WORLD) , vy = frand(0.0f,SIMD_WORLD);
    uint32_t n = (uint32_t) (rnd() % 300) + 1;
    for (uint32_t i=0; i<n; i++)
    {
      int kind = (int) (rnd() % 6);
      if (kind==0) { xs[i]=vx+155.0f; ys[i]=vy; }
      else if (kind==1) { xs[i]=vx; ys[i]=vy-150.0f; }
      else if (kind==2) { xs[i]=vx+93.0f; ys[i]=vy+124.0f; }            /* a 3-4-5 triangle : exactly 155 */
      else { xs[i]=vx+frand(-170.0f,170.0f); ys[i]=vy+frand(-170.0f,170.0f); }
    }
    uint32_t a = (uint32_t) (rnd() % n) , b = a + (uint32_t) (rnd() % (n-a+1));
    float r2 = (rnd() & 1) ? 155.0f*155.0f : 150.0f*150.0f;
    uint32_t m1 = simd_within(xs,ys,a,b,vx,vy,r2,k1,d1);
    uint32_t m2 = simd_within_scalar(xs,ys,a,b,vx,vy,r2,k2,d2);
    if ( (m1!=m2) || (!same(k1,k2,sizeof(uint32_t)*m1)) || (!same(d1,d2,sizeof(float)*m1)) )
    { fprintf(stderr,"simd_within differs ( range %u..%u , %u against %u )\n",a,b,m1,m2); fails++; break; }
  }

  /* STATE records */
  for (uint32_t i=0; i<N; i++) { for (int j=0; j<16; j++) { rec[i][j] = (uint8_t) rnd(); } idx[i] = (uint32_t) (rnd() % N); }
  simd_copy_records(o1,(const uint8_t (*)[16]) rec,idx,N);
  for (uint32_t j=0; j<N; j++) { memcpy(o2+j*13,rec[idx[j]],13); }
  if (!same(o1,o2,(size_t) N*13)) { fprintf(stderr,"simd_copy_records differs\n"); fails++; }

  if (fails) { fprintf(stderr,"simd self-test : the %s path does NOT match the scalar reference\n",SIMD_PATH); return 1; }
  printf("simd self-test : the %s path matches the scalar reference bit for bit\n",SIMD_PATH);
  return 0;
}
