/*
 * The batched per-player work of a tick , in SIMD : every kernel here runs over flat struct-of-arrays data
 * ( game.c ) and comes in three builds , picked at compile time by what -march=native says the box has :
 *
 *   AVX-512  16 lanes , masked loads for the tails , compress-stores to pack the survivors of a filter
 *            ( the official box , an Ice Lake c6in.2xlarge , has it )
 *   AVX2      8 lanes , a 256-entry permutation table to pack the survivors of a filter
 *   scalar    the reference : everything else must give exactly what it gives
 *
 * "Exactly" is literal. The bots recompute every position in f32 , and visibility at 150 / 155 units is a
 * comparison of a float , so a SIMD path is only correct if it performs the very same IEEE operations as the
 * scalar one : a subtraction , two multiplications and an addition , never a fused multiply-add ( the whole
 * build uses -ffp-contract=off , which intrinsics respect ) , and divisions , not reciprocal estimates. Lanes
 * are independent , so this holds lane by lane. build.sh checks it on the box that will run the server : it
 * builds src/simd_selftest.c with the same flags and runs it , and if a SIMD path disagrees with the scalar
 * reference by a single bit it drops to the next narrower one.
 */
#ifndef STARFALL_SIMD_H_INCLUDED
#define STARFALL_SIMD_H_INCLUDED

#include <stdint.h>
#include <string.h>

#if defined(__AVX512F__) && !defined(STARFALL_NO_SIMD)
 #define SIMD_AVX512 1
 #define SIMD_PATH "AVX-512"
#elif defined(__AVX2__) && !defined(STARFALL_NO_SIMD)
 #define SIMD_AVX2 1
 #define SIMD_PATH "AVX2"
#else
 #define SIMD_PATH "scalar"
#endif
#if defined(__SSE2__)
 #include <immintrin.h>
#endif

#define SIMD_WORLD 10000.0f
#define SIMD_STEP  5.0f
#define SIMD_CELL  25.0f
#define SIMD_GRID  400

/* Output arrays of simd_within need this many spare entries past what can be filled : the AVX2 path stores
 * whole vectors and only then counts how many of them were wanted. */
#define SIMD_SLACK 16

/* ======================================================================== scalar reference */

/* One tick of movement for slots [0,n) : x = clamp(x + 5*dx , 0 , 10000) , y likewise. A slot standing still
 * has ( dx , dy ) = ( 0 , 0 ) , and x + 0 is x , so there is no need to skip anyone. */
static inline void simd_move_scalar(float * xs,float * ys,const float * dxs,const float * dys,uint32_t n)
{
  for (uint32_t i=0; i<n; i++)
  {
    float x = xs[i] + dxs[i]*SIMD_STEP;
    float y = ys[i] + dys[i]*SIMD_STEP;
    xs[i] = (x<0.0f) ? 0.0f : (x>SIMD_WORLD) ? SIMD_WORLD : x;
    ys[i] = (y<0.0f) ? 0.0f : (y>SIMD_WORLD) ? SIMD_WORLD : y;
  }
}

/* The 25-unit grid cell of every position in [0,10000] : row * 400 + column , x = 10000 being in cell 399. */
static inline void simd_cells_scalar(const float * xs,const float * ys,uint32_t * out,uint32_t n)
{
  for (uint32_t i=0; i<n; i++)
  {
    int cx = (int) (xs[i]/SIMD_CELL) , cy = (int) (ys[i]/SIMD_CELL);
    if (cx>SIMD_GRID-1) { cx=SIMD_GRID-1; }
    if (cy>SIMD_GRID-1) { cy=SIMD_GRID-1; }
    if (cx<0) { cx=0; }
    if (cy<0) { cy=0; }
    out[i] = (uint32_t) (cy*SIMD_GRID+cx);
  }
}

/* The AOI filter : every k in [a,b) with ( gx[k]-vx )^2 + ( gy[k]-vy )^2 <= r2 , in order , with that
 * squared distance. Returns how many. */
static inline uint32_t simd_within_scalar(const float * gx,const float * gy,uint32_t a,uint32_t b,float vx,float vy,float r2,uint32_t * outK,float * outD2)
{
  uint32_t m = 0;
  for (uint32_t k=a; k<b; k++)
  {
    float dx = gx[k]-vx , dy = gy[k]-vy;
    float d2 = dx*dx + dy*dy;
    if (d2<=r2) { outK[m]=k; outD2[m]=d2; m++; }
  }
  return m;
}

/* ======================================================================== AVX-512 */
#if SIMD_AVX512

static inline void simd_move(float * xs,float * ys,const float * dxs,const float * dys,uint32_t n)
{
  const __m512 step = _mm512_set1_ps(SIMD_STEP) , lo = _mm512_setzero_ps() , hi = _mm512_set1_ps(SIMD_WORLD);
  for (uint32_t i=0; i<n; i+=16)
  {
    __mmask16 m = (n-i>=16) ? (__mmask16) 0xFFFF : (__mmask16) ((1u<<(n-i))-1u);
    __m512 x = _mm512_maskz_loadu_ps(m,xs+i) , y = _mm512_maskz_loadu_ps(m,ys+i);
    x = _mm512_add_ps(x,_mm512_mul_ps(_mm512_maskz_loadu_ps(m,dxs+i),step));
    y = _mm512_add_ps(y,_mm512_mul_ps(_mm512_maskz_loadu_ps(m,dys+i),step));
    _mm512_mask_storeu_ps(xs+i,m,_mm512_min_ps(_mm512_max_ps(x,lo),hi));
    _mm512_mask_storeu_ps(ys+i,m,_mm512_min_ps(_mm512_max_ps(y,lo),hi));
  }
}

static inline void simd_cells(const float * xs,const float * ys,uint32_t * out,uint32_t n)
{
  const __m512 cell = _mm512_set1_ps(SIMD_CELL);
  const __m512i top = _mm512_set1_epi32(SIMD_GRID-1) , zero = _mm512_setzero_si512() , grid = _mm512_set1_epi32(SIMD_GRID);
  for (uint32_t i=0; i<n; i+=16)
  {
    __mmask16 m = (n-i>=16) ? (__mmask16) 0xFFFF : (__mmask16) ((1u<<(n-i))-1u);
    __m512i cx = _mm512_cvttps_epi32(_mm512_div_ps(_mm512_maskz_loadu_ps(m,xs+i),cell));
    __m512i cy = _mm512_cvttps_epi32(_mm512_div_ps(_mm512_maskz_loadu_ps(m,ys+i),cell));
    cx = _mm512_max_epi32(_mm512_min_epi32(cx,top),zero);
    cy = _mm512_max_epi32(_mm512_min_epi32(cy,top),zero);
    _mm512_mask_storeu_epi32(out+i,m,_mm512_add_epi32(_mm512_mullo_epi32(cy,grid),cx));
  }
}

static inline uint32_t simd_within(const float * gx,const float * gy,uint32_t a,uint32_t b,float vx,float vy,float r2,uint32_t * outK,float * outD2)
{
  const __m512 X = _mm512_set1_ps(vx) , Y = _mm512_set1_ps(vy) , R2 = _mm512_set1_ps(r2);
  const __m512i iota = _mm512_setr_epi32(0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);
  uint32_t m = 0;
  for (uint32_t k=a; k<b; k+=16)
  {
    __mmask16 live = (b-k>=16) ? (__mmask16) 0xFFFF : (__mmask16) ((1u<<(b-k))-1u);
    __m512 dx = _mm512_sub_ps(_mm512_maskz_loadu_ps(live,gx+k),X);
    __m512 dy = _mm512_sub_ps(_mm512_maskz_loadu_ps(live,gy+k),Y);
    __m512 d2 = _mm512_add_ps(_mm512_mul_ps(dx,dx),_mm512_mul_ps(dy,dy));
    __mmask16 in = _mm512_mask_cmp_ps_mask(live,d2,R2,_CMP_LE_OQ);
    _mm512_mask_compressstoreu_epi32(outK+m,in,_mm512_add_epi32(_mm512_set1_epi32((int) k),iota));
    _mm512_mask_compressstoreu_ps(outD2+m,in,d2);
    m += (uint32_t) __builtin_popcount((unsigned) in);
  }
  return m;
}

/* ======================================================================== AVX2 */
#elif SIMD_AVX2

static inline void simd_move(float * xs,float * ys,const float * dxs,const float * dys,uint32_t n)
{
  const __m256 step = _mm256_set1_ps(SIMD_STEP) , lo = _mm256_setzero_ps() , hi = _mm256_set1_ps(SIMD_WORLD);
  uint32_t i = 0;
  for (; i+8<=n; i+=8)
  {
    __m256 x = _mm256_add_ps(_mm256_loadu_ps(xs+i),_mm256_mul_ps(_mm256_loadu_ps(dxs+i),step));
    __m256 y = _mm256_add_ps(_mm256_loadu_ps(ys+i),_mm256_mul_ps(_mm256_loadu_ps(dys+i),step));
    _mm256_storeu_ps(xs+i,_mm256_min_ps(_mm256_max_ps(x,lo),hi));
    _mm256_storeu_ps(ys+i,_mm256_min_ps(_mm256_max_ps(y,lo),hi));
  }
  simd_move_scalar(xs+i,ys+i,dxs+i,dys+i,n-i);
}

static inline void simd_cells(const float * xs,const float * ys,uint32_t * out,uint32_t n)
{
  const __m256 cell = _mm256_set1_ps(SIMD_CELL);
  const __m256i top = _mm256_set1_epi32(SIMD_GRID-1) , zero = _mm256_setzero_si256() , grid = _mm256_set1_epi32(SIMD_GRID);
  uint32_t i = 0;
  for (; i+8<=n; i+=8)
  {
    __m256i cx = _mm256_cvttps_epi32(_mm256_div_ps(_mm256_loadu_ps(xs+i),cell));
    __m256i cy = _mm256_cvttps_epi32(_mm256_div_ps(_mm256_loadu_ps(ys+i),cell));
    cx = _mm256_max_epi32(_mm256_min_epi32(cx,top),zero);
    cy = _mm256_max_epi32(_mm256_min_epi32(cy,top),zero);
    _mm256_storeu_si256((__m256i *) (out+i),_mm256_add_epi32(_mm256_mullo_epi32(cy,grid),cx));
  }
  simd_cells_scalar(xs+i,ys+i,out+i,n-i);
}

/* For each 8-bit mask , the lanes that are set , moved to the front ( a left-pack ). */
extern uint32_t simdPackLUT[256][8];
static inline void simd_init(void)
{
  for (uint32_t mask=0; mask<256; mask++)
  {
    uint32_t n = 0;
    for (uint32_t lane=0; lane<8; lane++) { if (mask & (1u<<lane)) { simdPackLUT[mask][n++] = lane; } }
    while (n<8) { simdPackLUT[mask][n++] = 0; }
  }
}
#define SIMD_NEEDS_INIT 1

static inline uint32_t simd_within(const float * gx,const float * gy,uint32_t a,uint32_t b,float vx,float vy,float r2,uint32_t * outK,float * outD2)
{
  const __m256 X = _mm256_set1_ps(vx) , Y = _mm256_set1_ps(vy) , R2 = _mm256_set1_ps(r2);
  const __m256i iota = _mm256_setr_epi32(0,1,2,3,4,5,6,7);
  uint32_t m = 0 , k = a;
  for (; k+8<=b; k+=8)
  {
    __m256 dx = _mm256_sub_ps(_mm256_loadu_ps(gx+k),X);
    __m256 dy = _mm256_sub_ps(_mm256_loadu_ps(gy+k),Y);
    __m256 d2 = _mm256_add_ps(_mm256_mul_ps(dx,dx),_mm256_mul_ps(dy,dy));
    uint32_t in = (uint32_t) _mm256_movemask_ps(_mm256_cmp_ps(d2,R2,_CMP_LE_OQ));
    if (in==0) { continue; }
    __m256i perm = _mm256_loadu_si256((const __m256i *) simdPackLUT[in]);
    _mm256_storeu_si256((__m256i *) (outK+m),_mm256_permutevar8x32_epi32(_mm256_add_epi32(_mm256_set1_epi32((int) k),iota),perm));
    _mm256_storeu_ps(outD2+m,_mm256_permutevar8x32_ps(d2,perm));
    m += (uint32_t) __builtin_popcount(in);
  }
  return m + simd_within_scalar(gx,gy,k,b,vx,vy,r2,outK+m,outD2+m);
}

/* ======================================================================== no SIMD */
#else
static inline void simd_move(float * xs,float * ys,const float * dxs,const float * dys,uint32_t n) { simd_move_scalar(xs,ys,dxs,dys,n); }
static inline void simd_cells(const float * xs,const float * ys,uint32_t * out,uint32_t n) { simd_cells_scalar(xs,ys,out,n); }
static inline uint32_t simd_within(const float * gx,const float * gy,uint32_t a,uint32_t b,float vx,float vy,float r2,uint32_t * outK,float * outD2)
{ return simd_within_scalar(gx,gy,a,b,vx,vy,r2,outK,outD2); }
#endif

#ifndef SIMD_NEEDS_INIT
static inline void simd_init(void) { }
#endif

/* ======================================================================== STATE records */

/* Copy n 13-byte STATE records , picked by idx out of a table of 16-byte slots , back to back into o. Each
 * record goes as one 16-byte load and store ( SSE2 , which every x86-64 has ) , the next one overwriting the
 * 3 bytes of padding the last one dragged along , so o needs 3 spare bytes past n*13. */
static inline void simd_copy_records(uint8_t * o,const uint8_t (*rec)[16],const uint32_t * idx,uint32_t n)
{
#if defined(__SSE2__)
  for (uint32_t j=0; j<n; j++) { _mm_storeu_si128((__m128i *) (o+j*13),_mm_load_si128((const __m128i *) rec[idx[j]])); }
#else
  for (uint32_t j=0; j<n; j++) { memcpy(o+j*13,rec[idx[j]],13); }
#endif
}

#endif
