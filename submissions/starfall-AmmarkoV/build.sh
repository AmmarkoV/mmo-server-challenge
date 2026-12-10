#!/usr/bin/env bash
# Runs as a normal user from inside this folder. Fetches the pinned AmmarServer and Out on Parole commits ,
# turns Out on Parole's city into the terrain map , fetches three.js for the browser client , builds AmmarServer's
# library , and links ./build/starfall.
set -euo pipefail
cd "$(dirname "$0")"
HERE="$(pwd)"
BUILD="$HERE/build"
mkdir -p "$BUILD"

# AmmarServer , the HTTP server behind the browser client and the observatory ( src/http.c ) , pinned by commit.
# It needs API mode ( AmmServer_StartAPI and the AmmServer_APIResponseWrite* writers ) and the WebSocket
# hand-over ( AmmServer_SetAPIWebSocketHandler ) that ws.c takes browser sockets from.
AMMARSERVER_REPO="https://github.com/AmmarkoV/AmmarServer.git"
AMMARSERVER_COMMIT="bc269d36acdd636b129278635a9237c72b6efefa"
AMMARSERVER="$BUILD/AmmarServer"

if [ -n "${AMMARSERVER_SRC:-}" ]; then
  # Develop against a local checkout ; CI and the scoring box never set this and build the pinned commit.
  echo "== AmmarServer from \$AMMARSERVER_SRC=$AMMARSERVER_SRC"
  rm -rf "$AMMARSERVER"
  mkdir -p "$AMMARSERVER"
  cp -a "$AMMARSERVER_SRC/CMakeLists.txt" "$AMMARSERVER_SRC/src" "$AMMARSERVER/"
  [ -d "$AMMARSERVER_SRC/cmake" ] && cp -a "$AMMARSERVER_SRC/cmake" "$AMMARSERVER/"
  # a development tree has old objects and libraries lying around : none of them go near this binary
  find "$AMMARSERVER/src" -type f \( -name '*.a' -o -name '*.so' -o -name '*.o' \) -delete
else
  echo "== AmmarServer @ $AMMARSERVER_COMMIT"
  if [ ! -d "$AMMARSERVER/.git" ]; then
    rm -rf "$AMMARSERVER"
    git init -q "$AMMARSERVER"
    git -C "$AMMARSERVER" remote add origin "$AMMARSERVER_REPO"
  fi
  git -C "$AMMARSERVER" fetch -q --depth 1 origin "$AMMARSERVER_COMMIT"
  git -C "$AMMARSERVER" -c advice.detachedHead=false checkout -q FETCH_HEAD
fi
if ! grep -q 'AmmServer_SetAPIWebSocketHandler' "$AMMARSERVER/src/AmmServerlib/AmmServerlib.h"; then
  echo "AmmarServer at $AMMARSERVER has no AmmServer_SetAPIWebSocketHandler : starfall needs a version with the WebSocket hand-over" >&2
  exit 1
fi

# Out on Parole ( https://github.com/shaydex-codes/outonparole , by shaydex ) , the game this one is themed on ,
# pinned by commit. Its city ( src/world.c : the block layout , the avenues , the street widths ) becomes the core
# terrain map and the browser client's city plan , through src/citygen.c , and its CC0 sound effects go to the
# client. Nothing of it is linked into the server.
OUTONPAROLE_REPO="https://github.com/shaydex-codes/outonparole.git"
OUTONPAROLE_COMMIT="0c6b50ffc9a3043a0d8f08d224565d20dbccd294"
OUTONPAROLE="$BUILD/outonparole"

if [ -n "${OUTONPAROLE_SRC:-}" ]; then
  echo "== Out on Parole from \$OUTONPAROLE_SRC=$OUTONPAROLE_SRC"
  rm -rf "$OUTONPAROLE"
  mkdir -p "$OUTONPAROLE"
  cp -a "$OUTONPAROLE_SRC/src" "$OUTONPAROLE_SRC/assets" "$OUTONPAROLE_SRC/README.md" "$OUTONPAROLE/"
  OUTONPAROLE_LABEL="shaydex-codes/outonparole (local checkout)"
else
  echo "== Out on Parole @ $OUTONPAROLE_COMMIT"
  if [ ! -d "$OUTONPAROLE/.git" ]; then
    rm -rf "$OUTONPAROLE"
    git init -q "$OUTONPAROLE"
    git -C "$OUTONPAROLE" remote add origin "$OUTONPAROLE_REPO"
  fi
  git -C "$OUTONPAROLE" fetch -q --depth 1 origin "$OUTONPAROLE_COMMIT"
  git -C "$OUTONPAROLE" -c advice.detachedHead=false checkout -q FETCH_HEAD
  OUTONPAROLE_LABEL="shaydex-codes/outonparole@$OUTONPAROLE_COMMIT"
fi

# The city : terrain.txt ( which the bots load too ) , roads.txt ( where the asphalt is , for the game's own
# drivers ) and web/city.json are committed , and this checks that the
# pinned commit still gives exactly them. REGEN_CITY=1 writes them anew instead ( after moving the pin ).
cc -std=gnu11 -O2 -Wall -Wextra -o "$BUILD/citygen" src/citygen.c -lm
"$BUILD/citygen" "$OUTONPAROLE/src/world.c" "$BUILD/terrain.txt" "$BUILD/roads.txt" "$BUILD/city.json" "$OUTONPAROLE_LABEL"
mkdir -p web
for pair in "terrain.txt:terrain.txt" "roads.txt:roads.txt" "city.json:web/city.json"; do
  gen="$BUILD/${pair%%:*}" ; dst="${pair#*:}"
  if [ ! -f "$dst" ] || [ "${REGEN_CITY:-0}" = 1 ]; then
    cp "$gen" "$dst"
    echo "== wrote $dst"
  elif ! cmp -s "$gen" "$dst"; then
    echo "build.sh: $dst is not what Out on Parole @ ${OUTONPAROLE_COMMIT} gives ( REGEN_CITY=1 ./build.sh rewrites it )" >&2
    exit 1
  fi
done

# Out on Parole's CC0 sound effects ( Kenney , OpenGameArt : see its README ) for the browser client. The client
# plays without them if they are missing.
mkdir -p web/sfx
for f in cash pickup door ui punch; do
  if [ -f "$OUTONPAROLE/assets/sfx/$f.ogg" ]; then cp "$OUTONPAROLE/assets/sfx/$f.ogg" "web/sfx/$f.ogg"; fi
done

# three.js ( MIT , https://github.com/mrdoob/three.js ) for the 3D browser client , pinned by release and checked
# by hash. r170 is the last release whose module build is one file. It goes to web/vendor/ with its licence and a
# gzipped copy , which AmmarServer serves to browsers that take gzip ( src/http.c ).
THREE_TAG="r170"
THREE_SHA256="08fd7545d13d2c7fb65ab691530a802dafefd638596501854f267d0fb13c39e7"
mkdir -p web/vendor
if [ -n "${THREE_JS:-}" ]; then
  echo "== three.js from \$THREE_JS=$THREE_JS"
  cp "$THREE_JS" web/vendor/three.module.min.js
elif ! echo "$THREE_SHA256  web/vendor/three.module.min.js" | sha256sum -c --status 2>/dev/null; then
  echo "== three.js @ $THREE_TAG"
  curl -fsSL -o "$BUILD/three.module.min.js" "https://raw.githubusercontent.com/mrdoob/three.js/$THREE_TAG/build/three.module.min.js"
  curl -fsSL -o "$BUILD/three.LICENSE" "https://raw.githubusercontent.com/mrdoob/three.js/$THREE_TAG/LICENSE"
  echo "$THREE_SHA256  $BUILD/three.module.min.js" | sha256sum -c --status \
    || { echo "build.sh: three.js $THREE_TAG does not have the expected hash" >&2; exit 1; }
  cp "$BUILD/three.module.min.js" web/vendor/three.module.min.js
  cp "$BUILD/three.LICENSE" web/vendor/three.LICENSE.txt
fi
gzip -9 -n -c web/vendor/three.module.min.js > web/vendor/three.module.min.js.gz

# -O3 -march=native : built on the box that runs it. -flto=auto : AmmarServer's archives hold LTO objects , so
# the final link optimises across both. AmmarServer's CMakeLists sets CMAKE_C_FLAGS itself , so ours go in
# through CMAKE_C_FLAGS_RELEASE , and gcc-ar / gcc-ranlib index the LTO archives.
OPT_FLAGS="-O3 -DNDEBUG -march=native -mtune=native -flto=auto"

cmake -S "$AMMARSERVER" -B "$AMMARSERVER/build" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS_RELEASE="$OPT_FLAGS" \
      -DCMAKE_AR="$(command -v gcc-ar)" -DCMAKE_RANLIB="$(command -v gcc-ranlib)" > "$BUILD/cmake.log" 2>&1 \
  || { tail -n 40 "$BUILD/cmake.log" >&2; exit 1; }
# only the library target , not the Services/ applications that ship alongside it
make -C "$AMMARSERVER/build" -j"$(nproc)" AmmarServer > "$BUILD/make.log" 2>&1 \
  || { tail -n 60 "$BUILD/make.log" >&2; exit 1; }

AMMARSERVER_LIBS=(
  "$AMMARSERVER/src/AmmServerlib/libAmmarServer.a"
  "$AMMARSERVER/src/Hashmap/libHashmap.a"
  "$AMMARSERVER/src/InputParser/libInputParser_C.a"
)
for lib in "${AMMARSERVER_LIBS[@]}"; do
  [ -f "$lib" ] || { echo "build.sh: $lib was not produced by the AmmarServer build" >&2; exit 1; }
done

# The batch kernels ( src/simd.h ) are SIMD : AVX-512 where the box has it , else AVX2. They have to give bit
# for bit what the scalar reference gives , so they are checked here , on the box that will run them , with
# the flags they will be built with ; the first instruction set that passes is the one the server gets.
SIMD_FLAGS=""
SIMD_OK=0
for try in "" "-mno-avx512f" "-mno-avx512f -mno-avx2" "-DSTARFALL_NO_SIMD"; do
  if cc -std=gnu11 -O3 -march=native -mtune=native -ffp-contract=off $try -o "$BUILD/simd_selftest" src/simd_selftest.c -lm \
     && "$BUILD/simd_selftest"; then
    SIMD_FLAGS="$try"
    SIMD_OK=1
    break
  fi
  echo "build.sh: SIMD self-test failed with '${try:-native}' , trying a narrower instruction set" >&2
done
[ "$SIMD_OK" = 1 ] || { echo "build.sh: even the scalar kernels fail their self-test" >&2; exit 1; }

# -ffp-contract=off , at compile and at link ( where LTO compiles again ) : the bots recompute every step in
# f32 , and a fused multiply-add rounds x + 5*dx differently from how they do.
echo "== starfall"
cc -std=gnu11 $OPT_FLAGS $SIMD_FLAGS -ffp-contract=off -Wall -Wextra -Wno-unused-parameter \
   -I"$AMMARSERVER/src/AmmServerlib" \
   -o "$BUILD/starfall" \
   src/main.c src/net.c src/ws.c src/game.c src/terrain.c src/http.c \
   "${AMMARSERVER_LIBS[@]}" \
   -lpthread -lrt -lm

echo "== built $BUILD/starfall"
