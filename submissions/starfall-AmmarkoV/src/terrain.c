/*
 * The core terrain map ( docs/CORE.md -> Terrain ) : the city of Out on Parole as 400 x 400 cells of 25 units ,
 * each a bitmask of the layers allowed there. build.sh generates terrain.txt from the pinned Out on Parole
 * commit ( src/citygen.c ) , and the bots load the very same file.
 *
 *   '3'  anywhere open ( streets , pavement , yards , plazas , parks , sand ) : on foot ( layer 0 ) or in a car ( 1 )
 *   '0'  a solid building
 * Which of the open cells are asphalt is in roads.txt , for the game's own drivers ( terrain_load_roads ).
 *
 * Also the two places the hotspot path meets the map : a draw that lands on a cell no hotspot layer allows is
 * drawn again , and after 1,000 misses the hotspot goes to the centre of the nearest cell that allows one
 * ( the reference is HotspotPath in crates/common/src/core.rs and snap_hotspot in map.rs ).
 */
#include "starfall.h"

#include <stdio.h>
#include <math.h>

uint8_t terrainCells[GRID*GRID+TERRAIN_PAD];
uint8_t roadCells[GRID*GRID];
uint8_t terrainFree = 0xF;
uint8_t terrainHot  = 0xF;

static int hexval(char c)
{
  if ( (c>='0') && (c<='9') ) { return c-'0'; }
  if ( (c>='A') && (c<='F') ) { return c-'A'+10; }
  if ( (c>='a') && (c<='f') ) { return c-'a'+10; }
  return -1;
}

/* roads.txt : 400 lines of 400 '0' / '1' , which cells are asphalt. The core map lets a car on lawns , plazas and
 * sand too , so the game's own drivers ( the police , the armoured van ) and the street races , body shops and
 * lockups need to know where the streets are. Not part of the core : the bots never read it. */
int terrain_load_roads(const char * path)
{
  for (int i=0; i<GRID*GRID; i++) { roadCells[i] = (uint8_t) ((terrainCells[i]>>LAYER_CAR) & 1u); }
  FILE * f = fopen(path,"rb");
  if (f==0) { return 0; }
  static uint8_t rows[GRID*GRID];
  char line[1024];
  int row = 0 , bad = 0;
  while ( (row<GRID) && fgets(line,sizeof(line),f) )
  {
    size_t n = strcspn(line,"\r\n");
    if (n==0) { continue; }
    if (n!=GRID) { bad = 1; break; }
    for (int c=0; c<GRID; c++)
    {
      if ( (line[c]!='0') && (line[c]!='1') ) { bad = 1; break; }
      rows[row*GRID+c] = (uint8_t) (line[c]=='1');
      if ( rows[row*GRID+c] && (!((terrainCells[row*GRID+c]>>LAYER_CAR) & 1u)) ) { bad = 1; break; }   /* a road no car may use */
    }
    if (bad) { break; }
    row++;
  }
  fclose(f);
  if ( bad || (row!=GRID) ) { fprintf(stderr,"starfall: %s is not 400 rows of 400 '0' / '1' that the terrain map lets a car on\n",path); return -1; }
  memcpy(roadCells,rows,sizeof(rows));
  return 1;
}

void terrain_open(void)
{
  memset(terrainCells,1,GRID*GRID);
  memset(terrainCells+GRID*GRID,0,TERRAIN_PAD);
  terrainFree = terrainHot = 0x1;
}

int terrain_load(const char * path)
{
  FILE * f = fopen(path,"rb");
  if (f==0) { return 0; }
  static char line[4096];
  int row = 0 , headerDone = 0 , hotSet = 0;
  uint8_t freeMask = 0xF , hotMask = 0xF;
  int ok = 1;
  while (fgets(line,sizeof(line),f))
  {
    size_t n = strlen(line);
    while ( (n>0) && ((line[n-1]=='\n')||(line[n-1]=='\r')) ) { line[--n] = 0; }
    if (!headerDone)
    {
      int isFree = (strncmp(line,"free ",5)==0) , isHot = (strncmp(line,"hotspot ",8)==0);
      if (isFree || isHot)
      {
        const char * v = line + (isFree ? 5 : 8);
        while (*v==' ') { v++; }
        int m = hexval(v[0]);
        if ( (m<=0) || ((v[1]!=0)&&(v[1]!=' ')) ) { fprintf(stderr,"starfall: %s : bad header line \"%s\"\n",path,line); ok = 0; break; }
        if (isFree) { freeMask = (uint8_t) m; } else { hotMask = (uint8_t) m; hotSet = 1; }
        continue;
      }
      headerDone = 1;
    }
    if (n==0) { continue; }                       /* trailing empty lines */
    if ( (row>=GRID) || (n!=GRID) ) { fprintf(stderr,"starfall: %s : line %d is %zu characters , not %d ( or there are too many lines )\n",path,row+1,n,GRID); ok = 0; break; }
    for (int c=0; c<GRID; c++)
    {
      int v = hexval(line[c]);
      if (v<0) { fprintf(stderr,"starfall: %s : '%c' is not a hex digit ( line %d )\n",path,line[c],row+1); ok = 0; break; }
      terrainCells[row*GRID+c] = (uint8_t) v;
    }
    if (!ok) { break; }
    row++;
  }
  fclose(f);
  if ( ok && (row!=GRID) ) { fprintf(stderr,"starfall: %s has %d rows , not %d\n",path,row,GRID); ok = 0; }
  if (!ok) { return -1; }
  memset(terrainCells+GRID*GRID,0,TERRAIN_PAD);
  terrainFree = freeMask;
  terrainHot  = hotSet ? hotMask : freeMask;
  return 1;
}

static inline int64_t cl64(double v)
{
  int64_t c = (int64_t) floor(v / (double) CELL);
  return (c<0) ? 0 : (c>GRID-1) ? GRID-1 : c;
}

int terrain_hot_at(double x,double y)
{
  return (terrainCells[cl64(y)*GRID+cl64(x)] & terrainHot)!=0;
}

/* The centre of the nearest cell that allows a hotspot layer : straight-line distance from ( x , y ) , ties
 * to the lower cell index , searched ring by ring outwards until no further ring can hold anything nearer. */
void terrain_snap_hotspot(double * x,double * y)
{
  const int64_t c0 = cl64(*x) , r0 = cl64(*y);
  if (terrainCells[r0*GRID+c0] & terrainHot) { return; }
  int found = 0;
  double bd = 0.0;
  int64_t bi = 0;
  for (int64_t ring=1; ring<GRID; ring++)
  {
    if ( found && ((double) ring - 0.5) * (double) CELL > bd ) { break; }
    int64_t ra = (r0-ring<0) ? 0 : r0-ring , rb = (r0+ring>GRID-1) ? GRID-1 : r0+ring;
    int64_t ca = (c0-ring<0) ? 0 : c0-ring , cb = (c0+ring>GRID-1) ? GRID-1 : c0+ring;
    for (int64_t r=ra; r<=rb; r++)
    {
      for (int64_t c=ca; c<=cb; c++)
      {
        if ( (llabs(r-r0)!=ring) && (llabs(c-c0)!=ring) ) { continue; }
        int64_t i = r*GRID+c;
        if (!(terrainCells[i] & terrainHot)) { continue; }
        double cx = ((double) c + 0.5) * (double) CELL , cy = ((double) r + 0.5) * (double) CELL;
        double d = sqrt((cx-*x)*(cx-*x) + (cy-*y)*(cy-*y));
        if ( (!found) || (d<bd) || ((d==bd)&&(i<bi)) ) { found = 1; bd = d; bi = i; }
      }
    }
  }
  if (found)
  {
    *x = ((double) (bi % GRID) + 0.5) * (double) CELL;
    *y = ((double) (bi / GRID) + 0.5) * (double) CELL;
  }
}
