/*
 * citygen : turns the city of Out on Parole ( https://github.com/shaydex-codes/outonparole , by shaydex ) into
 * this game's core terrain map and the browser client's city plan.
 *
 * Out on Parole builds its city in src/world.c from a few tables : a 9 x 9 block layout ( R residential ,
 * S shops , B beach shops , D downtown , I industrial , P park , X police , H hospital ) , which of its ten
 * streets each way are avenues , how wide avenues and streets are , and where the outer sidewalks end. build.sh
 * fetches a pinned commit of it , and this tool reads those tables straight out of its world.c and lays the
 * same city over the challenge's 10,000 x 10,000 world :
 *
 *   arterials   the ten streets each way , avenues 4 cells ( 100 units ) wide , streets 3 , spaced like
 *               world.c's make_grid ( equal shares of the span , each jittered by 0.86 - 1.14 )
 *   blocks      the 81 blocks between them , each of the kind the layout says , cut by local streets
 *               ( 2 cells wide ) into lots : 4 x 4 in residential , shops and downtown , 3 x 3 on the beach ,
 *               2 x 2 in industrial , none in the park and around the police station and the hospital
 *   solids      the buildings nobody walks through : a house on every residential lot ( 'h' ) , a shop on
 *               every shopping lot ( 's' ) , a shack on every beach lot ( 'b' ) , the downtown towers ( 'T' ) ,
 *               the warehouses ( 'W' ) , the police station ( 'X' ) and the hospital ( 'H' ) ; everything
 *               else , yards , plazas , parks and sand , is open on foot
 *
 * terrain.txt ( docs/CORE.md -> Terrain ) :  '3' open ( on foot or in a car : streets , yards , plazas , parks ,
 * sand ) , '0' solid. roads.txt ( the game's own , not the core's ) : '1' where it's asphalt , '0' elsewhere.
 * Layer 0 ( on foot ) is free , layer 1 ( a car ) is locked until the player buys one. The tool checks every
 * validity rule of the core before it writes anything , and fails if the map would break one.
 *
 *   citygen <outonparole/src/world.c> <terrain.txt out> <roads.txt out> <city.json out> <source label>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define GRID   400
#define CELL   25.0
#define WORLD  10000.0
#define NL     10                  /* streets each way in world.c */
#define NB     9                   /* blocks each way             */

#define T_SOLID 0x0
#define T_FOOT  0x1
#define T_ROAD  0x3

static uint8_t cells[GRID*GRID];
static uint8_t roads[GRID*GRID];       /* 1 : asphalt ( roads.txt ) */

/* ------------------------------------------------------------------ reading world.c */
static char * slurp(const char * path)
{
  FILE * f = fopen(path,"rb");
  if (f==0) { fprintf(stderr,"citygen: cannot open %s\n",path); exit(1); }
  fseek(f,0,SEEK_END);
  long n = ftell(f);
  fseek(f,0,SEEK_SET);
  char * s = (char *) malloc((size_t) n+1);
  if ( (s==0) || (fread(s,1,(size_t) n,f)!=(size_t) n) ) { fprintf(stderr,"citygen: cannot read %s\n",path); exit(1); }
  s[n] = 0;
  fclose(f);
  return s;
}

static const char * must_find(const char * src,const char * what)
{
  const char * p = strstr(src,what);
  if (p==0) { fprintf(stderr,"citygen: world.c no longer has \"%s\" : the pinned Out on Parole commit and this tool disagree\n",what); exit(1); }
  return p+strlen(what);
}

static float find_float(const char * src,const char * what)
{
  const char * p = must_find(src,what);
  char * end = 0;
  float v = strtof(p,&end);
  if (end==p) { fprintf(stderr,"citygen: no number after \"%s\" in world.c\n",what); exit(1); }
  return v;
}

static void find_bools(const char * src,const char * what,int out[NL])
{
  const char * p = must_find(src,what);
  for (int i=0; i<NL; i++)
  {
    while ( (*p) && ((*p<'0')||(*p>'9')) ) { p++; }
    if ( (*p!='0') && (*p!='1') ) { fprintf(stderr,"citygen: %s should list %d zeros and ones\n",what,NL); exit(1); }
    out[i] = *p-'0';
    p++;
  }
}

static char layout[NB][NB+1];

static void find_layout(const char * src)
{
  const char * p = must_find(src,"layout[9] = {");
  for (int j=0; j<NB; j++)
  {
    p = strchr(p,'"');
    if (p==0) { fprintf(stderr,"citygen: the block layout in world.c has fewer than %d rows\n",NB); exit(1); }
    p++;
    for (int i=0; i<NB; i++)
    {
      char c = p[i];
      if (strchr("RSBDIPXH",c)==0) { fprintf(stderr,"citygen: block kind '%c' in world.c's layout is new to this tool\n",c); exit(1); }
      layout[j][i] = c;
    }
    if (p[NB]!='"') { fprintf(stderr,"citygen: layout row %d of world.c is not %d blocks long\n",j,NB); exit(1); }
    layout[j][NB] = 0;
    p += NB+1;
  }
}

/* ------------------------------------------------------------------ laying it out */
static uint64_t rs = 0x0A7011E00C17ULL;      /* fixed : the same city every build */
static double rnd01(void)
{
  uint64_t z = (rs += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  z ^= z >> 31;
  return (double) (z >> 11) * (1.0 / 9007199254740992.0);
}

struct span { int a,w,av; };                  /* cells [a , a+w) */
static struct span cols[NL],rows[NL];

struct block
{
  int i,j;
  char kind;
  int c0,r0,c1,r1;                            /* inclusive */
  int nsx,nsy;
  struct span sx[4],sy[4];                    /* local streets */
};
static struct block blocks[NB*NB];

struct solid { int c0,r0,c1,r1; char kind; };
static struct solid solids[8192];
static int nsolids = 0;

static void fill(int c0,int r0,int c1,int r1,uint8_t v)
{
  for (int r=r0; r<=r1; r++) { for (int c=c0; c<=c1; c++) { if ((r>=0)&&(r<GRID)&&(c>=0)&&(c<GRID)) { cells[r*GRID+c] = v; } } }
}

static void add_solid(int c0,int r0,int c1,int r1,char kind)
{
  if ( (c1<c0) || (r1<r0) ) { return; }
  fill(c0,r0,c1,r1,T_SOLID);
  solids[nsolids++] = (struct solid) { c0,r0,c1,r1,kind };
}

/* which side of its lot a house or a shack stands on : fixed by where the lot is */
static unsigned lot_hash(int c,int r)
{
  uint32_t h = (uint32_t) c*374761393u + (uint32_t) r*668265263u;
  h = (h ^ (h>>13)) * 1274126177u;
  return (unsigned) (h ^ (h>>16)) >> 7;
}

/* world.c's make_grid : street centres from the outer street to the outer street , gaps jittered */
static void arterials(struct span * out,const int av[NL],float lo_o,float hi_o,float sw,float hwAv,float hwSt)
{
  float rh0 = av[0] ? hwAv : hwSt , rh9 = av[NL-1] ? hwAv : hwSt;
  double lo = lo_o + sw + rh0 , hi = hi_o - sw - rh9;
  double gap[NL-1] , tot = 0.0;
  for (int i=0; i<NL-1; i++) { gap[i] = 0.86 + 0.28*rnd01(); tot += gap[i]; }
  double g = lo;
  for (int i=0; i<NL; i++)
  {
    double wpos = (g - lo_o) / (hi_o - lo_o) * WORLD;       /* metres in world.c -> units here */
    int w = av[i] ? 4 : 3;
    int centre = (int) floor(wpos / CELL);
    int a = centre - w/2;
    if (a<1) { a = 1; }
    if (a+w>GRID-1) { a = GRID-1-w; }
    out[i] = (struct span) { a,w,av[i] };
    if (i<NL-1) { g += gap[i] / tot * (hi - lo); }
  }
}

/* nsub lots across [a , b] with ( nsub - 1 ) local streets of width w between them */
static int local_streets(int a,int b,int nsub,int w,struct span * out)
{
  int L = b-a+1;
  if ( (nsub<2) || (L < nsub*5 + (nsub-1)*w) ) { return 0; }
  double lot = (double) (L - (nsub-1)*w) / nsub;
  for (int k=1; k<nsub; k++)
  {
    int s = a + (int) lround(k*lot + (k-1)*w);
    out[k-1] = (struct span) { s,w,0 };
  }
  return nsub-1;
}

static void lots_of(const struct block * b,int axis,int * starts,int * ends,int * n)
{
  int a = axis ? b->r0 : b->c0 , e = axis ? b->r1 : b->c1;
  const struct span * s = axis ? b->sy : b->sx;
  int ns = axis ? b->nsy : b->nsx;
  *n = 0;
  int cur = a;
  for (int k=0; k<ns; k++) { starts[*n] = cur; ends[*n] = s[k].a-1; (*n)++; cur = s[k].a+s[k].w; }
  starts[*n] = cur; ends[*n] = e; (*n)++;
}

static void build(void)
{
  memset(cells,T_FOOT,sizeof(cells));
  for (int i=0; i<NL; i++)
  {
    fill(cols[i].a,0,cols[i].a+cols[i].w-1,GRID-1,T_ROAD);
    fill(0,rows[i].a,GRID-1,rows[i].a+rows[i].w-1,T_ROAD);
  }
  for (int j=0; j<NB; j++)
  {
    for (int i=0; i<NB; i++)
    {
      struct block * b = &blocks[j*NB+i];
      b->i = i; b->j = j; b->kind = layout[j][i];
      b->c0 = cols[i].a+cols[i].w; b->c1 = cols[i+1].a-1;
      b->r0 = rows[j].a+rows[j].w; b->r1 = rows[j+1].a-1;
      int nsub = 1;
      switch (b->kind)
      {
        case 'R' : case 'S' : case 'D' : nsub = 4; break;
        case 'B' : nsub = 3; break;
        case 'I' : nsub = 2; break;
        default  : nsub = 1; break;      /* P , X , H */
      }
      b->nsx = local_streets(b->c0,b->c1,nsub,2,b->sx);
      b->nsy = local_streets(b->r0,b->r1,nsub,2,b->sy);
      for (int k=0; k<b->nsx; k++) { fill(b->sx[k].a,b->r0,b->sx[k].a+b->sx[k].w-1,b->r1,T_ROAD); }
      for (int k=0; k<b->nsy; k++) { fill(b->c0,b->sy[k].a,b->c1,b->sy[k].a+b->sy[k].w-1,T_ROAD); }

      int xs[8],xe[8],nx,ys[8],ye[8],ny;
      lots_of(b,0,xs,xe,&nx);
      lots_of(b,1,ys,ye,&ny);
      int mx = (b->c0+b->c1)/2 , my = (b->r0+b->r1)/2;
      switch (b->kind)
      {
        case 'D' :                       /* a tower on every downtown lot , a plaza around it */
          for (int v=0; v<ny; v++) for (int u=0; u<nx; u++)
          {
            int w = xe[u]-xs[u]+1 , h = ye[v]-ys[v]+1;
            int tw = (w-4>6) ? 6 : w-4 , th = (h-4>6) ? 6 : h-4;
            if ( (tw<2) || (th<2) ) { continue; }
            int c0 = xs[u]+(w-tw)/2 , r0 = ys[v]+(h-th)/2;
            add_solid(c0,r0,c0+tw-1,r0+th-1,'T');
          }
          break;
        case 'I' :                       /* a warehouse on every industrial lot , the yard around it */
          for (int v=0; v<ny; v++) for (int u=0; u<nx; u++)
          {
            int w = xe[u]-xs[u]+1 , h = ye[v]-ys[v]+1;
            int ww = (w-6>12) ? 12 : w-6 , wh = (h-6>7) ? 7 : h-6;
            if ( (ww<3) || (wh<3) ) { continue; }
            int c0 = xs[u]+(w-ww)/2 , r0 = ys[v]+(h-wh)/2;
            add_solid(c0,r0,c0+ww-1,r0+wh-1,'W');
          }
          break;
        case 'R' :                       /* a house on every lot , set to one side of its yard */
          for (int v=0; v<ny; v++) for (int u=0; u<nx; u++)
          {
            int w = xe[u]-xs[u]+1 , h = ye[v]-ys[v]+1;
            int hw = (w*2)/5 , hh = (h*2)/5;
            if ( (hw<2) || (hh<2) || (w-hw<4) || (h-hh<4) ) { continue; }
            int left = lot_hash(xs[u],ys[v]) & 1;
            int c0 = left ? xs[u]+2 : xe[u]-1-hw , r0 = ys[v]+(h-hh)/2;
            add_solid(c0,r0,c0+hw-1,r0+hh-1,'h');
          }
          break;
        case 'S' :                       /* a shop across the back of every lot , parking in front of it */
          for (int v=0; v<ny; v++) for (int u=0; u<nx; u++)
          {
            int w = xe[u]-xs[u]+1 , h = ye[v]-ys[v]+1;
            int sw = w-4 , sh = (h*2)/5;
            if ( (sw<2) || (sh<2) || (h-sh<4) ) { continue; }
            add_solid(xs[u]+2,ys[v]+1,xs[u]+1+sw,ys[v]+sh,'s');
          }
          break;
        case 'B' :                       /* a beach shack on every lot , the sand around it */
          for (int v=0; v<ny; v++) for (int u=0; u<nx; u++)
          {
            int w = xe[u]-xs[u]+1 , h = ye[v]-ys[v]+1;
            int bw = (w*2)/5 , bh = h/3;
            if ( (bw<2) || (bh<2) || (w-bw<4) || (h-bh<4) ) { continue; }
            int left = lot_hash(xs[u],ys[v]) & 1;
            int c0 = left ? xs[u]+2 : xe[u]-1-bw;
            add_solid(c0,ys[v]+2,c0+bw-1,ys[v]+1+bh,'b');
          }
          break;
        case 'X' : add_solid(mx-7,my-4,mx+6,my+3,'X'); break;   /* the police station   */
        case 'H' : add_solid(mx-6,my-4,mx+7,my+3,'H'); break;   /* the hospital         */
        default : break;
      }
    }
  }
}

/* ------------------------------------------------------------------ the core's validity rules */
static int validate(void)
{
  int bad = 0;
  long blocked = 0 , road = 0;
  for (int i=0; i<GRID*GRID; i++) { if (cells[i]==T_SOLID) { blocked++; } if (cells[i]&2) { road++; } }
  double frac = (double) blocked / (GRID*GRID);
  if (frac>0.20) { fprintf(stderr,"citygen: %.1f%% of cells are solid , at most 20%% may be\n",100.0*frac); bad = 1; }

  for (int wy=0; wy<GRID/10; wy++) for (int wx=0; wx<GRID/10; wx++)
  {
    int open = 0;
    for (int r=wy*10; (r<wy*10+10)&&(!open); r++) for (int c=wx*10; c<wx*10+10; c++) { if (cells[r*GRID+c]) { open = 1; break; } }
    if (!open) { fprintf(stderr,"citygen: the 10 x 10 window at cell %d,%d is solid\n",wx*10,wy*10); bad = 1; }
  }

  /* every ( cell , layer ) state reaches every other : 4-neighbours on one layer , or a switch in a cell */
  uint8_t * seen = (uint8_t *) calloc(GRID*GRID,1);
  int * q = (int *) malloc(sizeof(int)*GRID*GRID*2);
  long states = 0 , reached = 0;
  int start = -1;
  for (int i=0; i<GRID*GRID; i++) { if (cells[i]&1) { states++; start = (start<0) ? i : start; } if (cells[i]&2) { states++; } }
  if (start<0) { fprintf(stderr,"citygen: no cell allows layer 0\n"); return 0; }
  int qh = 0 , qt = 0;
  q[qt++] = start*2; seen[start] |= 1;
  while (qh<qt)
  {
    int st = q[qh++] , cell = st>>1 , layer = st&1;
    reached++;
    int other = layer^1;
    if ( (cells[cell]>>other & 1) && !(seen[cell]>>other & 1) ) { seen[cell] |= (uint8_t) (1<<other); q[qt++] = cell*2+other; }
    int c = cell%GRID , r = cell/GRID;
    int nb[4] = { (c+1<GRID)?cell+1:-1 , (c>0)?cell-1:-1 , (r+1<GRID)?cell+GRID:-1 , (r>0)?cell-GRID:-1 };
    for (int k=0; k<4; k++)
    {
      int n = nb[k];
      if ( (n>=0) && (cells[n]>>layer & 1) && !(seen[n]>>layer & 1) ) { seen[n] |= (uint8_t) (1<<layer); q[qt++] = n*2+layer; }
    }
  }
  if (reached!=states) { fprintf(stderr,"citygen: only %ld of %ld ( cell , layer ) states are connected\n",reached,states); bad = 1; }

  /* the free layer on its own ( on foot ) reaches every cell it allows */
  memset(seen,0,GRID*GRID);
  qh = qt = 0; q[qt++] = start; seen[start] = 1;
  long foot = 0 , footReached = 0;
  for (int i=0; i<GRID*GRID; i++) { if (cells[i]&1) { foot++; } }
  while (qh<qt)
  {
    int cell = q[qh++] , c = cell%GRID , r = cell/GRID;
    footReached++;
    int nb[4] = { (c+1<GRID)?cell+1:-1 , (c>0)?cell-1:-1 , (r+1<GRID)?cell+GRID:-1 , (r>0)?cell-GRID:-1 };
    for (int k=0; k<4; k++) { int n = nb[k]; if ( (n>=0) && (cells[n]&1) && (!seen[n]) ) { seen[n] = 1; q[qt++] = n; } }
  }
  if (footReached!=foot) { fprintf(stderr,"citygen: on foot , only %ld of %ld cells can be reached\n",footReached,foot); bad = 1; }
  free(seen); free(q);

  long asphalt = 0;
  for (int i=0; i<GRID*GRID; i++) { asphalt += roads[i]; }
  fprintf(stderr,"citygen: %d solid buildings , %.2f%% of cells solid , %.1f%% drivable , %.1f%% asphalt , %ld states all connected\n",
          nsolids,100.0*frac,100.0*road/(GRID*GRID),100.0*asphalt/(GRID*GRID),states);
  return !bad;
}

/* ------------------------------------------------------------------ writing it out */
static void write_terrain(const char * path)
{
  FILE * f = fopen(path,"w");
  if (f==0) { fprintf(stderr,"citygen: cannot write %s\n",path); exit(1); }
  fputs("free 1\n",f);                         /* on foot is free ; a car ( layer 1 ) is bought */
  for (int r=0; r<GRID; r++)
  {
    for (int c=0; c<GRID; c++) { fputc("0123456789ABCDEF"[cells[r*GRID+c]],f); }
    fputc('\n',f);
  }
  fclose(f);
}

static void write_roads(const char * path)
{
  FILE * f = fopen(path,"w");
  if (f==0) { fprintf(stderr,"citygen: cannot write %s\n",path); exit(1); }
  for (int r=0; r<GRID; r++)
  {
    for (int c=0; c<GRID; c++) { fputc(roads[r*GRID+c] ? '1' : '0',f); }
    fputc('\n',f);
  }
  fclose(f);
}

static void write_json(const char * path,const char * source)
{
  FILE * f = fopen(path,"w");
  if (f==0) { fprintf(stderr,"citygen: cannot write %s\n",path); exit(1); }
  fprintf(f,"{\"source\":\"");
  for (const char * s=source; *s; s++) { if ((*s!='"')&&(*s!='\\')&&((unsigned char) *s>=0x20)) { fputc(*s,f); } }
  fprintf(f,"\",\"cell\":25,\"grid\":400,\n\"layout\":[");
  for (int j=0; j<NB; j++) { fprintf(f,"%s\"%s\"",j?",":"",layout[j]); }
  fprintf(f,"],\n\"cols\":[");
  for (int i=0; i<NL; i++) { fprintf(f,"%s[%d,%d,%d]",i?",":"",cols[i].a,cols[i].w,cols[i].av); }
  fprintf(f,"],\n\"rows\":[");
  for (int i=0; i<NL; i++) { fprintf(f,"%s[%d,%d,%d]",i?",":"",rows[i].a,rows[i].w,rows[i].av); }
  fprintf(f,"],\n\"blocks\":[\n");
  for (int k=0; k<NB*NB; k++)
  {
    const struct block * b = &blocks[k];
    fprintf(f,"%s{\"i\":%d,\"j\":%d,\"k\":\"%c\",\"r\":[%d,%d,%d,%d],\"sx\":[",k?",\n":"",b->i,b->j,b->kind,b->c0,b->r0,b->c1,b->r1);
    for (int s=0; s<b->nsx; s++) { fprintf(f,"%s[%d,%d]",s?",":"",b->sx[s].a,b->sx[s].w); }
    fprintf(f,"],\"sy\":[");
    for (int s=0; s<b->nsy; s++) { fprintf(f,"%s[%d,%d]",s?",":"",b->sy[s].a,b->sy[s].w); }
    fprintf(f,"]}");
  }
  fprintf(f,"],\n\"solids\":[\n");
  for (int k=0; k<nsolids; k++)
  {
    const struct solid * s = &solids[k];
    fprintf(f,"%s[%d,%d,%d,%d,\"%c\"]",k?(k%8?",":",\n"):"",s->c0,s->r0,s->c1,s->r1,s->kind);
  }
  fprintf(f,"]}\n");
  fclose(f);
}

int main(int argc,char ** argv)
{
  if (argc!=6) { fprintf(stderr,"usage : citygen <outonparole/src/world.c> <terrain.txt> <roads.txt> <city.json> <source label>\n"); return 1; }
  char * src = slurp(argv[1]);

  find_layout(src);
  int ax[NL],az[NL];
  find_bools(src,"ax[10] = {",ax);
  find_bools(src,"az[10] = {",az);
  float xmin = find_float(src,"xmin_o = ") , xmax = find_float(src,"xmax_o = ");
  float zmin = find_float(src,"zmin_o = ") , zmax = find_float(src,"zmax_o = ");
  float sw   = find_float(src,"#define SW ");
  /* hw_of : "return av ? <avenue half width> : <street half width>;" */
  const char * hw = must_find(src,"static float hw_of(bool av) { return av ? ");
  char * end = 0;
  float hwAv = strtof(hw,&end);
  const char * colon = strchr(end,':');
  float hwSt = colon ? strtof(colon+1,0) : 0.0f;
  if ( (xmax<=xmin) || (zmax<=zmin) || (hwAv<=0) || (hwSt<=0) ) { fprintf(stderr,"citygen: world.c's city extents make no sense\n"); return 1; }

  /* world.c draws the x streets first , then the z ones , with one stream of jitter : so does this */
  arterials(cols,ax,xmin,xmax,sw,hwAv,hwSt);
  arterials(rows,az,zmin,zmax,sw,hwAv,hwSt);
  build();
  /* A car goes anywhere you can walk : a lawn , a plaza , the sand. Which cells are asphalt goes to roads.txt , for
   * the game's own drivers ( the police , the armoured van ) and its street races , body shops and lockups. */
  for (int i=0; i<GRID*GRID; i++) { roads[i] = (uint8_t) (cells[i]==T_ROAD); if (cells[i]==T_FOOT) { cells[i] = T_ROAD; } }
  if (!validate()) { fprintf(stderr,"citygen: the map breaks the core's terrain rules , nothing written\n"); return 1; }
  write_terrain(argv[2]);
  write_roads(argv[3]);
  write_json(argv[4],argv[5]);
  free(src);
  return 0;
}
