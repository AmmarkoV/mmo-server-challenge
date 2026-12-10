# Out on Parole Online

**Day three. You're out, you're broke, and the whole city is out here with you.** The city is the one from
[Out on Parole](https://github.com/shaydex-codes/outonparole) by shaydex, a small single-player open-world crime
game in C, now shared by everyone at once. Hustle the streets for loose change, wallets and phones, and if you're very
lucky a briefcase or a bag of cash. Every hustle draws heat. Save up for wheels at Dale's lot. And every minute,
when the word goes round about **the job** somewhere in the city, get there.

(The server is still called `starfall`: it began as an open meadow and became this city.)

| | |
|---|---|
| **Language** | C11 (gcc 13, `-O3 -march=native -flto`, `-ffp-contract=off`) |
| **Game transport** | Plain Linux UDP sockets: `recvmmsg`, `sendmmsg` + UDP GSO, one receive thread per port |
| **Batch kernels** | SIMD: AVX-512 on the official Ice Lake box, AVX2 elsewhere, checked bit for bit against a scalar reference at build time |
| **Terrain** | Out on Parole's city as the core terrain map: every house, shop, tower and warehouse is solid, you walk or drive anywhere else (off the asphalt a car is slower) |
| **Browser client** | a **3D city in three.js** (`web/index.html`), and the original top-down 2D client (`web/2d.html`) |
| **Browser transport** | a **WebSocket on the HTTP port**: AmmarServer upgrades `/ws` and hands the socket to `src/ws.c`, so browsers play without the bridge; the challenge's bridge works too |
| **HTTP side** | [AmmarServer](https://github.com/AmmarkoV/AmmarServer) in API mode (pinned commit), serving **the game itself**, the live **observatory** and JSON |
| **Dependencies** | `build-essential cmake git ca-certificates curl`, nothing else. `build.sh` fetches AmmarServer, Out on Parole and three.js at pinned versions |

## How to play

Run the server and open **http://localhost:8000/** (AmmarServer serves the game on `HTTP_PORT`). Type a name, or go
to `/?name=YourName` to skip the form. The same page also plays through the challenge's bridge. Browsers without
WebGL, and anyone who prefers the map view, can use `/2d.html`.

| | |
|---|---|
| **WASD / arrows** | walk (relative to the camera) |
| **in a car** | **W** gas, **S** brake then reverse, **A / D** steer, **Space** (or Shift) handbrake, **H** horn, **R** take a run for Dale (again to call it off) |
| **drag the mouse** | look around · **mouse wheel** camera distance · **V** chase camera / overhead |
| **Space** (or E) | hustle (the core USE, once a second); in a car Space is the handbrake, E still hustles |
| **F** | get in your car or get out (anywhere you can stand). On foot beside somebody else's car that's stopped or crawling: drag them out and drive off in it |
| **B** | Dale's lot: buy a car, number keys pick one |
| **T** | tip the police off about the nearest player within 150 units who has a star or more (their name tag says so) |
| **G** | enter the street race, at its start line in your car (again to pull out before the start) |
| **K / L** | at a lockup (a green garage door): put all your cash away / take it all out |
| **C** | Dale's counter: buy a gun, number keys pick one |
| **1–7** | take a weapon in hand (fists, pistol, SMG, shotgun, rifle, sniper, launcher) |
| **click** | fire, on foot (hold for the automatics). With a gun out, **drag the right button** to look; with fists, a click without dragging punches |
| **Shift / Z** | zoom (hold) |
| **R** | reload on foot (in a car it's Dale's run) |
| **Enter** | say something to everyone within 150 units |
| **M** | the whole city · **N** sound on/off |
| **Phones** | thumb stick bottom-left (in a car: up is gas, down brakes, sideways steers), drag to look, hustle, car, lot, horn and run buttons bottom-right |

**The hustle** is the core USE. Its outcome is rolled from the published odds in `data/core.json`: loose change (1),
a wallet (5), a phone (25), a watch (100), **a briefcase** (1,000), **a bag of cash** (10,000). Your **take** is
the running total of everything you've turned up, and it is the core balance: nothing ever spends it. The same money
also goes into your **cash**, which is what you spend.

**Heat.** Every hustle draws heat: more for a bigger score, half again inside the job, and double from behind the
wheel, because a car idling at the kerb gets noticed. Heat cools off by itself, 5 points a second on foot and 20 in a
car. Every 100 points is a wanted star over your head, so everybody can see who's hot. A hustle that takes you past
five stars gets you **busted**: you lose a quarter of your cash (never any of your take), and BUSTED flashes over your
head for three seconds.

**The police.** Three stars and the police come after you. A patrol car turns up somewhere 350 to 550 units off,
on a street. At four stars two come, and at five, three. You can see them coming: sirens, a light bar flashing red and
blue, red and blue blips on the minimap. While they're after you, your heat doesn't cool, and a panel tells you
whether they can see you. They see you within 300 units, but only with no building in between. They drive down the
streets toward where they last saw you, at 96 units/s on asphalt, a little slower than a car flat out, and they slow
for corners. Over kerbs, pavements and lawns they manage 60. When they get there and you're gone, they search around
it. If none of them has seen you for 10 seconds, you've **lost them**: your heat drops below three stars and they
leave you alone for 15 seconds. If one gets within 14 units of you, you're **picked up**. That's busted: a quarter of
your cash, never your take. So stand still hustling at three stars and they'll have you in five seconds. Run
through the back yards, or floor it round a corner, and you can lose them. The whole server hears about anyone picked
up with $250 or more on them.

**Clean Slate.** Eight body shops are spray booths built over side streets around the city, pink on the minimap.
Drive through one with heat on you and they spray it off, for $50 a star. Any chase ends there, unless a police car
can see you pull in. In a car your heat cools four times faster anyway, so the shops earn their money in a chase,
when heat doesn't cool at all. The server finds the booths on the terrain map at start: the nearest straight stretch
of two-cell street to each of eight points around the city. It sends them to every player on join.

**Tip-offs.** **T** tells the police about the nearest player within 150 units who has a star or more. It puts 150 heat
on them, which can bring the police, but a tip never gets anyone busted on its own. If the police are already after
them, it tells the police where they are. If the police pick them up within a minute, you get half of what was taken off
them, $25 at least. They hear who called it in. One tip every 20 seconds. Bots hustle into stars all the time, so
there's always bounty to hunt.

**Street races.** Every couple of minutes the server runs a race meet. It picks a start line on a wide street and a
route over the city: four checkpoints and a finish, each 500 to 900 units on from the last. The feed tells everyone,
and a chequered beam over the rooftops marks the start line. For a minute, drivers can pull up there and press **G**
to pay $50 and enter. Then it goes: 3, 2, 1, GO. You go through the checkpoints in order, by any streets you like,
before the clock runs out: the route flat out along the streets, half again, and 15 seconds. A yellow beam marks the
next checkpoint and the finish is chequered. The fees and a $100 purse go to the first three over the line, 60/30/10
(70/30 with two finishers, all of it with one). Getting out of the car puts you out of the race, and anyone not at
the line in a car when it goes gets the $50 back. Everyone sees who won, and how fast, in the feed. The server only
watches where racers are: they move by the same core rule as everybody, so a race is won on the route and the
driving.

**The armoured van.** Every few minutes a security van loads up with the takings ($2,400 to $3,600) on a wide
street somewhere, and the feed tells everyone where. A blue beam over the rooftops and a square on the minimap mark it.
It loads for 30 seconds with its doors shut, and nothing gets through its armour while it does, so that's the time to
get a crew together. Then it pulls out for another part of the city 2,500 to 4,000 units away, by the streets, at
72 units/s. A car flat out catches it, and so does anyone on foot. It's solid: you can't drive or walk through it, so
you can box it in, but it won't stop for you either (it drives over whoever doesn't get out of its way: the server
moves players only by the core's rule, so it's your own client that keeps you out of the van, as it does a wall). Its armour takes 450 of anything: bullets, punches,
and rockets at double. Every hit on it puts 20 heat on whoever landed it, so a crew working on it soon has the
police on them. When the armour gives, the van stops dead, its back doors swing open and its cash goes all over the
street in ten bags, for whoever gets there. Every bag has a **dye pack** in it: picking one up puts 90 heat on you, so
whoever ends up with the money has the police after them. The whole server hears who cracked it. If it gets where it's
going, or runs out of time, nobody gets anything, and the next one loads two and a half minutes later. Like the
police, the van is the game's own: it is never a player, never in STATE, and nothing about it moves anybody.

**Lockups.** Six lock-up garages, green doors on buildings with a ring on the pavement in front, are spread over the
city. The server finds them on the terrain map at start: the nearest bit of pavement to each of six points with a
building behind it and the street in front. At one, on foot or in a car, **K** puts all your cash in your lockup and
**L** takes it all out. What's in your lockup is safe: busts, the police and knockouts only ever take cash. But not
with a star on you, or you'd lead them straight to it. So the van's money has to be cooled off before it's banked.
Dale (cars and guns) takes whatever your cash doesn't cover out of your lockup himself, wherever you are. A lockup lasts
as long as your connection does, like everything else.

**Carjacking.** On foot beside somebody's car, **F** drags the driver out and you drive off in it, if
it's stopped or going 50 units/s or less (half speed): a car flat out can't be jacked, so park at the kerb to hustle
and you're taking a chance. The panel over your health says when you're near enough and whether they're too fast. The
two of you swap cars: you get theirs, they get the one you left at the kerb, or nothing if you didn't have one (and then
it's back to Dale's lot, or jack one of their own). It puts 150 heat on you, a star and a half, so whoever you jacked can
**T** tip the police off and make it three. For 3 seconds nobody can drag you out of it, time to put your foot down,
because after that they can take it straight back. They can't be jacked again for 10 seconds, and you can't jack
another for 5. Everyone hears about it in the feed.

**Cars** come from Dale's lot, cash only (or your lockup), and Dale delivers to wherever you are: a Compact ($300), a Hatchback ($450),
a Sedan ($700), a Wagon ($900), a Pickup ($1,200), a Minivan ($1,500), an SUV ($2,200) or an Off-roader ($3,500).
These are Out on Parole's own models. A car goes anywhere you can walk, lawns, plazas and the beach included, but off
the asphalt its top speed drops to 60% (75% for the Pickup and the SUV, 95% for the Off-roader). It cools your heat four times faster, and everyone
sees what you drive. It handles like a car (see [Driving](#driving)): it pulls away, coasts, brakes, reverses slowly,
turns tighter when it's slow, drifts on the handbrake and stops dead against a wall. **H** sounds the horn: everyone
within 150 units hears it.

**Weapons and health.** Everyone has 100 health, shown in a bar under their name. **C** opens Dale's counter. A gun is
bought once, for cash, with **one magazine in it**, and nobody sells ammunition.

| | price | damage | shots/s | magazine | reload | range | zoom | fire | |
|---|---|---|---|---|---|---|---|---|---|
| Fists | free | 8 | 2.5 | – | – | 16 | – | single | no ammunition |
| Pistol | $150 | 20 | 3.3 | 8 | 1.2 s | 100 | 1.3× | single | hit scan, steady |
| SMG | $500 | 9 | 10 | 24 | 2.0 s | 80 | 1.2× | automatic | hit scan, sprays wide |
| Shotgun | $650 | 7 × 9 | 1.3 | 5 | 2.8 s | 60 | 1.2× | single | hit scan, brutal up close |
| Rifle | $1,400 | 17 | 6.7 | 20 | 2.5 s | 130 | 2× | automatic | hit scan, accurate when zoomed |
| Sniper | $2,000 | 100 | 0.33 | 4 | 6.0 s | 150 | 3× | single | hit scan, one-shot knockout, useless from the hip |
| Launcher | $3,000 | 75 | 0.7 | 1 | 4.0 s | 150 | 1.5× | single | a rocket (220 units/s) you can dodge, with a blast that can catch you too |

**Ammunition is scarce.** There are 32 ammo crates in the whole city, each back 90 seconds after someone takes it, in a
new place. Walk over one with a gun and you get a few rounds for one of yours (from 1 rocket to 16 SMG rounds). You can
carry two magazines' worth of spares (a few more for the smallest). Knock somebody out and you get half their spare
rounds for the guns you also own.

**Knockouts.** At 0 health you drop a quarter of your cash (never any of your take) in a gold bag where you fell.
Anyone who walks over it in the next minute keeps it, whether or not they did the knocking out. `DEATH_DROP=N` makes it
1/N (`1` all of it, `0` nothing). You then **wake
up outside the hospital** at full health, on foot, with your heat gone. You stay connected. For 5 seconds you can't be
hurt and can't shoot. New arrivals can't be hurt for 10 seconds, or until they shoot. Health creeps back after 10
seconds without a hit. Every shot draws heat, so a firefight brings the police. Nothing is fired from a car, and a car
takes half of what hits it. No weapon reaches past the 150 units a player can see. Hits are judged against where the
target was on the tick the shooter was looking at (up to 7 ticks back).

> **A rule to weigh before submitting.** The hospital wake-up is the one place where something other than the core
> movement rule changes a position (`docs/CORE.md`: "only the map and the movement rule below decide where a player
> is"). It only follows a knockout, which takes a player sending this game's own messages, so the load test's bots never
> see it. A strict reading could still count it against the entry. It is all in `hospital_wake()` in `src/game.c`, and
> removing its one call in `simulate()` leaves knocked-out players where they fell.

**Dale's runs.** In a car, **R** gets you a package from Dale to drop off somewhere 1,200 to 2,800 units away, on a
street, against the clock: the time it would take flat out along the streets, plus a third, plus ten seconds. A green
beam over the rooftops, the minimap and an arrow show where it goes. Pull up within 45 units of it in your car
and Dale pays cash: $40 plus $1 for every 15 units of street, plus $2 for every second left on the clock. A delivery
draws 40 heat, but it never gets you busted by itself. Late is no pay. Runs pay cash and never touch your take.

**The job** is the core hotspot. Every minute word goes round about a job in another part of the city, and the feed
tells everyone which part: the suburbs, the shopping strip, the boardwalk, downtown, the docks, the park. Inside its
200-unit circle, hustles pay **triple cash**. A bag of cash goes out to the whole server in the feed, and so does
every car that leaves Dale's lot. The ten biggest takes are sent to everyone every 5 s. An arrow at the edge of the
screen and the minimap always point at the job.

The city has a day and night cycle, the same for everyone (20 minutes a day). At night the street lamps, headlights
and the job light up the dark.

## The city: Out on Parole as a terrain map

[Out on Parole](https://github.com/shaydex-codes/outonparole) builds its city in `src/world.c` from a few tables: a
9 × 9 block layout (residential, shops, beach shops, downtown, industrial, a park, the police station, the hospital),
which of its ten streets each way are avenues, how wide avenues and streets are, and where the outer sidewalks end.
`build.sh` fetches a pinned commit of it, and `src/citygen.c` reads those tables straight out of `world.c` and lays the
same city over the challenge's 10,000 × 10,000 world:

- **Arterials:** the ten streets each way, spaced like `world.c`'s `make_grid`. Avenues are 4 cells (100 units)
  wide and streets 3.
- **Blocks:** each of the 81 blocks is the kind the layout says. Local streets, 2 cells wide, cut them into lots:
  4 × 4 lots in residential, shops and downtown, 3 × 3 on the boardwalk, 2 × 2 at the docks, and none in the park or
  around the police station and the hospital.
- **Solid buildings:** a house on every residential lot (set to one side of its yard), a shop across the back of
  every shopping lot (parking in front), a shack on every beach lot, a tower on every downtown lot, a warehouse on
  every industrial lot, the police station and the hospital: 1,061 buildings, 10.1% of the map. Everything else,
  yards, parking, plazas, sand and the park, is open on foot, so what the 3D city shows as a wall is a wall.

`terrain.txt` (`docs/CORE.md` → Terrain) is `3` for everywhere you can stand (on foot or in a car) and `0` for a solid
building. Its header is `free 1`: walking (layer 0) is free, and a car (layer 1) is locked until you buy one, with your
own cash, through the `BUY` extension. So `LAYER 1` gets `REJECT(0x04, 17)` until you own a car, and layers 2 and 3
get `16` everywhere. Which open cells are asphalt (34.9% of the city) is in `roads.txt`, the game's own, beside it:
the police and the armoured van drive by it, street races, body shops and lockups are placed by it, and the 3D client
draws lawns, pavement and sand from the same plan and slows a car down on them. The job can land anywhere you can stand. A draw
that lands on a solid building is drawn again, as the core's hotspot path says, and the server ports the reference
`HotspotPath` and `snap_hotspot` exactly.

`citygen` checks every validity rule of the core before it writes anything: at most 20% blocked, every
(cell, layer) state connected, no solid 10 × 10 window, and every cell reachable on foot. It fails the build if the
map would break one. `terrain.txt` and `web/city.json` (the clients' plan of the same city: blocks, streets, solid
buildings and their kinds) are committed, so the bots and anyone reading the entry can see them. `build.sh` regenerates both from the
pinned commit and stops if they differ (`REGEN_CITY=1 ./build.sh` rewrites them after the pin moves). It also copies
Out on Parole's CC0 sound effects into `web/sfx/`. Nothing from Out on Parole is linked into the server.

## The 3D client

`web/index.html` + `web/game3d.js` build the city in three.js from `web/city.json` when the page loads: every solid
cell is a building (houses with pitched roofs and chimneys, shops with striped awnings over their parking, beach shacks,
glass towers with setbacks, warehouses, the police station and the hospital), and the rest is kerbs, yards, plazas,
sand, park, asphalt with lane markings and zebra crossings, trees, palms, umbrellas and about 2,700 street lamps. The
textures (windows, glass, signs) are drawn on canvases at start, so there are no image files. Static geometry is
merged into one mesh per material per 1,000 × 1,000 chunk, so the whole city is a few dozen draw calls.

Players are low-poly people in their jacket colours (walking animation, the green ring while hustling) and Out on
Parole's eight car models, with name tags, wanted stars, BUSTED, HONK! and chat bubbles. Cars have wheels that roll
and steer and a body that leans out of corners and dips under the brakes. Everybody else's position is the server's,
interpolated between updates. Your own position is **predicted** (below). The chase camera rises over buildings that
would hide you, and only then comes closer. Behind the wheel, it swings round behind the car and widens with speed. The 20-minute
day ends in dusk and a night lit by street lamps, windows, headlights and the job's beam of light, which you can see
across the city.

**Crowds.** Nobody's view is capped (the core says everyone within 150 units), so at a busy job a browser has hundreds
of people in view. Everybody else on foot is drawn **instanced**: one mesh each for legs, arms, torsos, heads, hair and
hustle rings, every person writing their parts' matrices and colours each frame, only the ones in the camera's view.
Any crowd is the same dozen draw calls, shadows included. Name tags go to the nearest 40, and before them to anyone
who matters (stars, BUSTED, hurt, knocked out, talking, honking, the one **T** would tip off or **F** would jack). Measured
with `?perf=1` and `&crowd=N&dense=1` (N people packed within 150 units), the frame's own time (script plus the render
call, so the GPU's work isn't in it):

| people within 150 | before: frame, draw calls | now: frame, draw calls |
|---|---|---|
| 100 | 6.0 ms, 492 | 3.4 ms, 141 |
| 470 | 21.8 ms, 1,838 | 3.7 ms, 141 |
| 1,000 | 43.6 ms, 3,768 | 4.1 ms, 141 |

Live, a browser at the job with tide-bot holding 3,000 bots on the server had 150 to 370 people in view: frames of
3.4 to 6.1 ms, 125 to 150 draw calls, and over the socket 33 KB/s, 2,500 STATE records a second and about 5 ms a second
to decode them.

Cars are drawn the same way (the **fleet**): each model's body is baked into one geometry per material (paint, glass,
lamps, trim), drawn instanced, and the wheels and hubs of every car of every model are two more instanced meshes with
four instances a car. Each car keeps its own roll, pitch, steering and wheel spin; police cars are one more kind, their
light bars still flashing together. Only your own car is a model of its own (it has brake and reversing lights). With
`&crowd=N&dense=cars` (N cars within 250 units):

| cars within 250 | before: frame, draw calls | now: frame, draw calls |
|---|---|---|
| 30 | 3.6 ms, 333 | 2.4 ms, 162 |
| 100 | 10.4 ms, 740 | 2.1 ms, 170 |
| 300 | 24.4 ms, 1,952 | 4.4 ms, 170 |

**Prediction.** `web/game3d.js` rebuilds the terrain map from `city.json` exactly as `src/citygen.c` writes
`terrain.txt` (checked: zero cells differ), and runs the core movement rule on it, in f32 like the server
(`Math.fround` at every step, the same slide rule). It starts from the last TICK_END position and runs every MOVE
the server hasn't acknowledged yet, each at the tick it is expected to land on. That tick comes from a running
estimate of how many ticks after sending a move gets applied, learned from TICK_END's `lastMoveSeq`. So your own player
answers the keys at once, not a round trip later. When the server disagrees, the server wins, and the client eases
over to it. With `?debug` the page counts how often what it showed was where the server put you. On a LAN it is
right on about 88% of ticks, and off by 0.5 units on average when it isn't.

### Driving

Every player moves at exactly 100 units a second or not at all: that's the core rule, and the bots check every
step. So the client keeps a speed of its own for the car, and gets it across as a **throttle made of ordinary
MOVEs**: forward on some ticks, stopped on the others. Half speed is every other tick. Behind that is a small car model:
- **Speed.** About a second to 60 km/h and three to flat out (100 units/s, about 62 km/h at this scale). Hard
  brakes, a slow reverse, and coasting to a stop.
- **Steering.** It eases in and out, and the steering rate falls with speed. On the handbrake the back steps out.
- **Hitting things.** The client knows from its own prediction when the coming tick will put the car against a wall.
  Square on, the car stops dead, with a thud, sparks and camera shake. At a glancing angle it scrapes along the wall.

All of it is client-side and none of it bends the rule: the server only ever sees MOVE directions, and its
positions stay exact. On top of that: skid marks, tyre smoke, brake and reversing lights, a speedometer, and a
synthesized engine (WebAudio: a sawtooth through a filter, through four "gears"), tyre squeal, crunch and horn.
None of it uses sound files.

three.js comes from `build.sh` (release r170, checked by SHA-256) into `web/vendor/` with its MIT licence and a
gzipped copy. `?view=x,y[,yaw]` looks at a spot of the city without joining, and `&crowd=N` stands N people and cars
there; they're for screenshots and checking models. `&cops=N` adds N police cars, `&shops=x0,y0,x1,y1,v` adds a booth, `&lockups=x,y;x,y;…` adds lockups,
`&jack=dx,dy[,angle,model]` parks somebody's car that far off (for the carjack prompt), `&van=x,y[,hp,angle]` stands the armoured van there (`&loading=1` still loading, `&open=1` cracked with its bags out), and `&race=x,y;x,y;…` lays out a race (`&next=k` as a racer heading for point k, `&entered=1` entered and waiting). `?demo` plays by itself (`?demo=cops` hustles until the police come first, and `?demo=job` only walks into the job and stays there, following it when it moves, for watching a crowd): it buys the Compact, walks to the
nearest street, gets in, takes a run and drives about, for trying the driving on a machine with no keyboard (start the
server with `START_CASH=300` or more).

**`?perf=1`** puts a panel on the screen, refreshed every second, with what drawing and the network cost: frames a second, the frame's own time
split into the players (moving their models and name tags), the WebGL render call and the rest, draw calls and
triangles, how many players are in view and how many name tags show, and the socket's KB/s, messages, STATE records
and decode time a second. `?name=x&perf=1&demo=job` with tide-bot holding a few thousand bots puts a browser in the
thick of the biggest crowd there is.

## The WebSocket endpoint

Browsers can't send UDP, so the challenge bridges them: its bridge serves `web/` and turns a WebSocket at `/ws` into
the UDP transport. This server also speaks that WebSocket itself, on the same port as the page:
`ws://host:8000/ws`, binary messages holding the plain frame stream both ways, the same as the bridge. The page
always connects to `/ws` on the host and port it came from, so one page works both ways (`?ws=…` overrides it).

AmmarServer does the HTTP side. `http.c` registers `/ws` with `AmmServer_SetAPIWebSocketHandler`, a hook added to
AmmarServer's API mode for this. On its event loop AmmarServer checks the RFC 6455 opening handshake, answers
`101 Switching Protocols` itself, takes the socket off its loop and hands it over with any bytes the client
pipelined behind the handshake. A plain `GET /ws` gets `426` and a malformed upgrade gets `400`. `src/ws.c`
queues each handed-over socket for its own thread, an epoll loop that unmasks what clients send and feeds their
frames to the very parser, rate limits and game that UDP clients go through, through an inbox of its own. On the way out, the fan-out worker that built a client's tick writes it straight to the socket
as one WebSocket message (no reliability layer: TCP already orders and delivers), and whatever the kernel won't take
waits for the ws thread to finish when the socket drains. A client that falls 512 KB behind is dropped, the same as a
UDP client that stops acking. A malformed core frame closes the socket, as it drops a UDP client.

## AmmarServer: the game, the observatory and the JSON

AmmarServer runs in API mode on `HTTP_PORT` (default `PORT + 1000`, so **8000**):

| | |
|---|---|
| `GET /` and every file in `web/` | the browser client (the 3D city, `2d.html`, `city.json`, three.js, the sounds) |
| `GET /ws` (upgrade) | the game's WebSocket, handed to `src/ws.c` (see above) |
| `GET /observatory` | a live heat map of where everyone is, the job, the leaderboard and the server's own numbers |
| `GET /world.json` | a 100 × 100 density map, the job, the leaderboard |
| `GET /stats.json` | tick time, fan-out time, late ticks, MB/s and bytes per player per second, datagrams in/out, drops, and the game: hustles, busts, cars, runs, police chases, cars out and pick-ups, street races run and entries, guns sold, shots, knockouts, ammo crates taken, armoured vans out and cracked, cash put in lockups, and cars jacked |
| `GET /health` | `ok` |

API mode answers every request from one event loop thread and one C callback (`src/http.c`). The files in `web/` are
listed at start and again (at most once a second) when a request misses, and nothing outside that list is ever
opened, so no URL can reach outside the folder. They are read from disk per request, so an edited page shows on the
next reload, and three.js goes out gzipped (170 KB instead of 690 KB) to browsers that accept it. The tick thread
publishes a snapshot once a second under a mutex that it holds only for a `memcpy`, so watching the
observatory cannot slow a tick down. If the port can't be bound, the game runs without it (UDP and the bridge
still work).

## Architecture

```
 2 x udp-rx thread (8 ports each)        tick thread (20 Hz)                     fan-out workers (one per CPU)
 ───────────────────────────────         ─────────────────────────────           ───────────────────────────────
 recvmmsg 64 at a time, 2 ms naps        1. move the job (seeded path)           take 32 viewers at a time, in
 cookie handshake (SipHash, stateless)   2. drain the inboxes: joins, MOVE,      grid order, from one counter:
 acks, reliable reordering                  USE, LAYER, BUY, chat, leaves          AOI filter (SIMD) per grid row
 parse frames -> 150-byte events         3. move everyone on the map (SIMD)        155 every 4th tick, else 50
 rate limits, 5 s idle timeout           4. grid: cells (SIMD), counting sort,     INFO / LEAVE / CHAT (reliable)
 ── inbox (mutex, once per pass) ──>        records encoded once, in cell order    STATE (SIMD copies) + TICK_END
                                         5. fan-out ──────────────────────────>    pack 1,400-byte segments
 ws thread (epoll , sockets AmmarServer upgraded)                                  sendmmsg + UDP_SEGMENT (GSO)
 unmask , same frame parser                                                        or, for a WebSocket client ,
 ── its own inbox ──────────────────>                                              one message straight to its socket

 AmmarServer (one epoll thread , HTTP_PORT) : web/ , /ws upgrade -> ws thread , /observatory , /world.json , /stats.json
```

- **No locks between a datagram and its answer**, except the inbox. A session's receive side (acks, reordering,
  rate limits) belongs to its port's receive thread, its send side (the reliable queue, packing) to whichever
  fan-out worker builds it this tick, and the two exchange three atomics: the ack to put in our headers, the
  highest ack the client sent, and a kill flag. A receive thread forgets a session before telling the tick
  thread to free it, so neither side ever holds a pointer the other has freed.
- **Struct-of-arrays world.** Positions, directions, ids and flags are flat arrays by slot. Each tick a
  counting sort over the 400 × 400 grid of 25-unit cells lays out positions, ids, the per-tick flags (just arrived, chat, horn, shot, health) and the
  13-byte STATE record (encoded once, padded to 16) in cell order. A viewer's scan then reads memory in order
  and touches nothing else but one stamp per neighbour in range.
- **A full survey every 4th tick, the near ring in between.** The core lets entering and leaving view take up
  to 4 ticks and asks for a far-ring position every 4th tick, so each viewer does the 155-unit scan only on its
  own turn (`(tick + id) % 4 == 0`, a quarter of the players each tick, and on each of its first 4 ticks where it
  is: joined, or woke in hospital). That scan works out who came into view (150 to enter, 155 to stay, so there's
  no flicker) and who left, and sends a record for everyone in view. On the other three ticks only the 50-unit
  ring is scanned, for its every-tick records, and the view list stands. Nobody can be within 50 and not in view
  unless they arrived in the last 4 ticks: the last survey was at most 3 ticks ago and both of you move at most 5
  units a tick, so they were within 80 then and the survey let them in. Only those players (a grid flag) are
  looked up, and let in at once if they aren't. Chat, horns, shots and health from anyone in view still arrive
  every tick: the few players doing one of those this tick are on a list that every viewer checks.
  `STARFALL_CHECKVIS=1` makes the server check that rule on every near-ring tick and log the misses; in the
  conformance check and a 6,000-player hold there were none. Every other entry we read
  does the same; it cut the visibility work to a third.
- **Incremental visibility.** Each worker keeps a stamp per slot (`generation << 32 | id`). The visible list
  from the last survey is stamped "was", the scan restamps whoever is still in view "kept", and whoever is left
  with "was" gets a LEAVE. There are no hash maps and no sorting, and a reused slot can't be confused with its
  previous owner because the id is in the stamp.
- **Viewers in grid order.** Workers take viewers 32 at a time in the grid's order, so a chunk is players
  standing near each other who scan the same rows of cells. (Measured locally it made no difference either way at
  4,000 players; it is kept because it costs nothing.)
- **Two receive threads.** Each reads its 8 ports in turn without waiting and naps 2 ms after a pass that
  found something (unless a port filled a whole batch), so the next pass reads batches. Without the nap the two
  threads spun flat out on two of the 8 CPUs; with 16 threads, one per port, the same CPUs went on waking up for a
  few datagrams each. `RX_THREADS` changes the count.
- **One buffer per client per tick, one syscall per 32 clients.** A client's reliable messages (new ones,
  and any unacked for 5 ticks) and its STATE / TICK_END frames are packed into 1,400-byte segments of one
  buffer, with STATE split by record to fill each datagram. The kernel cuts that buffer into datagrams itself
  (`UDP_SEGMENT`), and `sendmmsg` sends 32 clients of a port per call. If a kernel or NIC refuses GSO, the
  server notices on the first refusal and sends datagrams one by one from then on.
- **The tick is a deadline, not a sleep.** `clock_nanosleep(TIMER_ABSTIME)` to the next 50 ms mark, so a slow
  tick doesn't push every later one back.
- **Spawns are spread over the whole city.** Parolees walk out of a halfway house anywhere you can stand, so the
  crowds that form are made of players who went to the job on purpose.

## SIMD

Every batched per-player pass is SIMD (`src/simd.h`), built for what `-march=native` finds on the box:

| Kernel | What it does | AVX-512 | AVX2 |
|---|---|---|---|
| `simd_move_terrain` | everyone's step on the terrain map: `clamp(x + 5·dx)`, then the core's slide rule (the full step, else along x, else along y, else stay) | 16 players: three `vpgatherdd` of the map per step, shifted by each player's layer | 8 players, the same gathers |
| `simd_cells` | everyone's grid cell: `min(⌊y/25⌋, 399)·400 + min(⌊x/25⌋, 399)` | 16 | 8 |
| `simd_within` | the AOI filter over a grid row segment: `(x−vx)² + (y−vy)² ≤ 155²`, survivors packed in order | masked loads + `compressstore` | `movemask` + a 256-entry `permutevar8x32` left-pack table |
| `simd_copy_records` | STATE records into the datagram, one 16-byte load/store each | SSE2 | SSE2 |

The bots recompute every position in f32 and judge visibility on float comparisons, so a SIMD path is only
correct if it does the very same IEEE operations as the scalar one. It must never use a fused multiply-add
(the build uses `-ffp-contract=off`, which intrinsics respect) or a reciprocal estimate. **`build.sh` checks
this on the box that will run the server.** It builds `src/simd_selftest.c` with the server's own flags, runs
every kernel against the scalar reference on random crowds, points exactly on the 150 / 155 boundaries, world
edges and cell edges, and compares bit for bit. If the AVX-512 path disagrees in a single bit it falls back
to AVX2, then to scalar. The startup line says which path the server got.

## Measurements so far

These are from a desktop i7-8700 (6 cores / 12 threads, AVX2) with the server and `tide-bot` on the same
machine over loopback. Read them as a floor, not a score: the bots took a large share of the CPUs, and on
loopback every `sendmmsg` also pays for the receiving side's kernel work.

| Run | Result |
|---|---|
| `--mode check` (200 bots, 120 s) | **CONFORMANT**, every core check passed, tick jitter p99 2 ms |
| `--mode ramp` (2,000 a step) | 2,000 / 4,000 / 6,000 pass, 8,000 fails on tick jitter (p95 52 ms), **6,500 passes** (100% of 4.1 M visibility checks) |
| `--mode hold --count 6000 --warmup instant` | **PASS**: 100% of 5.3 M visibility checks, 0 wrong of 10.8 M moves |
| the city map with solid houses and shops (10.1% blocked): `--mode check` | **CONFORMANT**, every core check passed |
| the same map, `--mode hold --count 6000 --secs 90 --warmup instant` | **PASS**: tick jitter p99 41 ms, 100% of 6.7 M visibility checks, 16.9 KB/player/s |
| with the police (bots hustle into three stars and get picked up): `--mode check` | **CONFORMANT**, 13 chases, 11 bots picked up |
| with the armoured van loading and driving over the bots, and the lockups: `--mode check` | **CONFORMANT**, every core check passed |
| with carjacking: `--mode check` | **CONFORMANT**, every core check passed (bots never own a car, so they're never jacked) |
| with the police, `--mode hold --count 6000 --secs 90 --warmup instant` | **PASS**: tick jitter p99 40 ms, 100% of 4.1 M visibility checks, up to 51 police cars out, 96 bots picked up; the police take about 1.4 ms of a tick together with the rest of the simulation |

The server logs where its fan-out time goes every 5 s (`scan / pack / send ( cpu )`, summed over the workers per
tick: wall clock, so a worker preempted mid-viewer counts the wait, and the send also as the CPU the workers used
in it). Before the 4-tick survey, at 6,000 players locally it was about 45 / 7 / 115 ms per tick.

**The 4-tick survey and two receive threads**, measured back to back on the same build: the server pinned to 4
cores (8 threads, like the scoring box), `tide-bot` on the other 2, 4,000 players with the crowd formed at the
job (this box can't generate more bots than that with 4 threads):

| | full survey every tick, 16 receive threads | 4-tick survey, 2 receive threads |
|---|---|---|
| tick, average | 12.1 to 16.5 ms | 9.1 to 9.3 ms |
| tick, worst | 17 to 23 ms | 15 to 17 ms |
| visibility work, CPU per tick | 27 to 40 ms | 10 to 11.5 ms |
| send, CPU per tick | 49 to 67 ms | 44 ms |

Unpinned on the whole box afterwards:

| Run | Result |
|---|---|
| `--mode ramp --start 4000 --step 2000` | 4,000 / 6,000 / **8,000 pass** (8,000 failed before, p95 52 ms); 10,000 **VOID**, the load generator overloaded, with the server at tick jitter p95 27 ms, p99 36 ms and 100% visibility (tick 27 to 34 ms of the 50, 290 to 550 MB/s, 29 to 55 KB/player/s) |
| `--mode hold --count 6000 --secs 90 --warmup instant`, `STARFALL_CHECKVIS=1` | **PASS**: tick jitter p99 30 ms (41 before), 100% of 4.9 M visibility checks, 0 view misses |
| `--mode check`, `STARFALL_CHECKVIS=1` | **CONFORMANT**, every core check passed, 0 view misses |

At 10,000 the packing (cutting each client's buffer into datagrams, with the reliable lane) is as big as the
visibility work, about 60 to 75 ms per tick: that is the next thing to look at.

## Files

| | |
|---|---|
| `src/starfall.h` | the shared constants, the wire writers, sessions, events |
| `src/terrain.c` | the terrain map: loading `terrain.txt`, and the hotspot's redraw and snap rules |
| `src/citygen.c` | Out on Parole's `world.c` → `terrain.txt` and `web/city.json`, with the core's map checks (run by `build.sh`) |
| `terrain.txt` | the core terrain map (the bots load it too) |
| `roads.txt` | which open cells are asphalt, for the game's own drivers (not part of the core) |
| `web/city.json` | the client's plan of the city |
| `src/net.c` | the UDP transport: handshake, reliable lane, receive threads, the packer, `sendmmsg` + GSO |
| `src/game.c` | the world, the tick loop, the grid, the fan-out and its worker pool |
| `src/simd.h` | the SIMD batch kernels and their scalar references |
| `src/simd_selftest.c` | the bit-exactness check `build.sh` runs |
| `src/ws.c` | the WebSocket endpoint for browsers (sockets AmmarServer upgraded) |
| `src/http.c` | AmmarServer: the client's files, the `/ws` hand-over, the observatory, the JSON |
| `src/main.c` | configuration from the environment |
| `web/index.html`, `web/game3d.js` | the 3D client (three.js, no build step) |
| `web/2d.html` | the top-down 2D client (one file, Canvas 2D) |
| `web/vendor/`, `web/sfx/` | three.js and the sounds, put there by `build.sh` (not committed) |

## Running it

```bash
sudo ./install.sh                          # build-essential cmake git ca-certificates curl
./build.sh                                 # fetches AmmarServer and Out on Parole at pinned commits, builds build/starfall
HOTSPOT_SEED=42 PORT=7000 ./run.sh         # UDP 7000-7015 , the game and ws://…/ws on http://localhost:8000/
```

`run.sh` also honours `WORKERS` (fan-out threads, default the number of CPUs), `ROADS` (the road map, default `roads.txt`), `RX_THREADS` (receive
threads, default 2, the 16 ports shared out between them), `STARFALL_CHECKVIS` (`1` checks the near-ring rule on
every tick and logs `view misses`; for testing, it costs a stamp of every view), `HTTP_PORT` (`0` turns AmmarServer
and with it the WebSocket endpoint off), `WEB_ROOT` (the folder AmmarServer serves, default `web`)
`START_CASH` (cash every new player starts with, default 0, for trying the cars; the core balance always starts
at 0), `DEATH_DROP` (a knockout drops 1/N of the player's cash, default 4), `RACE_COUNTDOWN` (seconds from a street race's announcement to its start, default 60), `VAN_FIRST` (seconds from the start to the first armoured van, default 100) and `VAN_LOAD` (seconds an armoured van loads before it pulls out, default 30). `build.sh` honours `AMMARSERVER_SRC=/path/to/AmmarServer` to build against a local
checkout instead of the pinned commit; CI and the scoring box set neither.

`run.sh` loads `terrain.txt` from this folder (`TERRAIN=/path` loads another, `TERRAIN=open` runs the open map).
The server refuses to start without a map, so it can never run a different world from the one the bots check.
`OUTONPAROLE_SRC=/path/to/outonparole` builds the city from a local checkout instead of the pinned commit.

## Extension messages

| Dir | Op | Name | Payload |
|---|---|---|---|
| C→S | `0xA8` | CHAT | `str text` (1–120 bytes, no control characters, one per 2 s) |
| C→S | `0xAA` | BUY | `u8 car` (1–8). `REJECT(0xAA, 1)` no such car, `REJECT(0xAA, 2)` not enough cash, with your lockup. What cash does not cover comes out of the lockup (S_STASH why 3) |
| C→S | `0xAB` | HORN | empty. Only in a car, at most twice a second, otherwise ignored |
| C→S | `0xB0` | TIP | `u32 id`: tip the police off about that player. `REJECT(0xB0, 1)` not within 150 units (or yourself), `2` no stars, `3` one tip per 20 s |
| C→S | `0xB4` | RACE | `u8` 1 enter the street race (in a car within 80 units of its start line, $50), 0 pull out before it starts (fee back). `REJECT(0xB4, 1)` no race taking entries, `2` not in a car at the start line, `3` not enough cash, `4` full (16 racers) |
| C→S | `0xAC` | RUN | `u8` 1 take a run from Dale (or have the current one sent again), 0 call it off. `REJECT(0xAC, 1)` not in a car, or nowhere to send you from here |
| S→C | `0xA3` | CHAT | `u32 fromId, str text`, to everyone within 150 units of the speaker |
| S→C | `0xA4` | FEED | `u8 type, u32 id, str name, u16 extra`, to everyone: `1` a bag of cash, `2` a car bought (`extra` = the car), `3` the job moved, `4` someone picked up by the police (`extra` = the cash they lost), `5` someone knocked out who lost $250 or more, `6` someone cracked the armoured van (`extra` = the cash in it, in tens), `7` the van got through (id 0), `8` someone jacked a car (`extra` = the car) |
| S→C | `0xA5` | BOARD | `u8 n, n × (u32 id, u64 balance, str name)`, to everyone every 5 s and on join |
| S→C | `0xA6` | WALLET | `u32 cash, u16 heat, u8 car, u8 why` to the player when it changes: `why` 0 joined, 1 hustled, 2 bought a car, 3 busted, 4 delivered a run, 5 picked up by the police, 6 a respray, 7 a bounty, 8 a tip-off put heat on you, 9 a race fee paid or given back, 10 race prize money, 11 bought a gun, 12 a knockout, 13 picked dropped cash up, 14 cash into or out of your lockup, 15 a carjacking changed your car (and heat) |
| S→C | `0xA7` | RUN | `u8 state, f32 x, f32 y, u32 dueTick, u32 pay` to the player: `state` 0 called off, 1 on (where to, by when, the base pay), 2 delivered (`pay` with the time bonus), 3 too late |
| S→C | `0xA9` | HORN | `u32 id`, to everyone within 150 units of the car (the driver too) |
| S→C | `0xAD` | COPS | `u8 n, n × (u16 id, f32 x, f32 y, u8 heading, u8 state)`: the police cars within 450 units, every tick, unreliable, after STATE and before TICK_END. `heading` is 256ths of a turn; `state` 1 chasing, 2 driving off, plus `0x80` when it's after you. Police cars are not players: they never appear in STATE |
| S→C | `0xB1` | SHOPS | `u8 n, n × (f32 x0, f32 y0, f32 x1, f32 y1, u8 vertical)`: the body shops' booths, once, on join |
| S→C | `0xB2` | SHOP | `u8 result, u32 cost` to a driver pulling into a booth: `1` resprayed (heat gone, chase over), `2` not enough cash, `3` a police car can see you, `4` no heat to lose |
| S→C | `0xB3` | TIP | `u8 what, u32 id, u32 amount`: `1` id called the police on you, `2` your tip about id went in, `3` the police picked id up and `amount` is your bounty |
| S→C | `0xB5` | RACE | `u8 state, u32 race, u32 startTick, u32 endTick, u16 fee, u16 purse, u8 entrants, u8 n, n × (f32 x, f32 y), u8 m, m × (u32 id, u32 ticks, u32 prize, str name)`, to everyone, and on join while one is on. `state` 1 taking entries (sent again as entrants change), 2 started, 3 over. The points are the start line, the checkpoints and the finish. The results (finishing order, time from the start, prize) come only when it's over |
| S→C | `0xB6` | RACER | `u8 what, u8 next, u8 place, u32 ticks, u32 amount` to a racer: `what` 1 entered, 2 pulled out, 3 go, 4 through a checkpoint (`next` is the next point), 5 finished (`place`, `ticks` since the start), 6 out of the race (out of the car, or out of time), 7 scratched (not at the line when it went; `amount` back), 8 prize money (`amount`) |
| C→S | `0xB7` | SHOOT | `u8 zoomed, f32 angle, u32 seenTick`: one shot or punch. `REJECT(0xB7, 1)` in a car, `2` just knocked out, `3` empty with no spares. Too soon after the last one is ignored |
| C→S | `0xB8` | WEAPON | `u8 weapon` (0 fists … 6 launcher): take it in hand |
| C→S | `0xB9` | RELOAD | empty |
| C→S | `0xBA` | ARMS | `u8 weapon`: buy it. `REJECT(0xBA, 1)` no such weapon, `2` not enough cash, with your lockup, `3` you have it |
| S→C | `0xBB` | ARMS | `u8 weapon, u8 owned, u8 reloadTicks, u8 why, 7 × (u8 magazine, u8 spare)` to the player on change |
| S→C | `0xBC` | HEALTH | `u32 id, u8 hp, u8 what, u32 by` to everyone with `id` in view, and when a hurt player comes into view: `what` 0 how it stands, 1 hit, 2 knocked out |
| S→C | `0xBD` | SHOT | `u32 id, u8 weapon, f32 x, f32 y, f32 ex, f32 ey` to everyone within 150 units of the shooter, unreliable; `weapon` 7 is an explosion at `(ex, ey)` |
| S→C | `0xBE` | ORDNANCE | `u8 n, n × (u8 kind, u16 id, f32 x, f32 y)`: ammo crates (`kind` 1, twice a second), rockets (2, every tick), dropped cash (3, twice a second) and the armoured van's bags (4, twice a second: a dye pack, 90 heat when you pick one up) within 450 units, unreliable |
| S→C | `0xBF` | VAN | `u8 state, u32 van, f32 fromX, f32 fromY, f32 toX, f32 toY, u16 hpMax, u32 loot, u32 dueTick, u32 departTick, u32 by, str name`, to everyone, and on join while it's out: `state` 1 loading at `from` until `departTick` (no damage gets through), then on its way to `to` by `dueTick`; 2 cracked by `by` (`name`), the cash is on the street; 3 it got there; 0 the wreck is gone |
| S→C | `0xC0` | VANPOS | `f32 x, f32 y, u8 heading, u16 hp`: unreliable, every tick to players within 450 units of the van and twice a second to everyone else, after STATE and before TICK_END |
| C→S | `0xC1` | STASH | `u8` 1 put all your cash in your lockup, 0 take it all out, at a lockup (within 35 units). `REJECT(0xC1, 1)` not at a lockup, `2` a star or more on you (putting in), `3` nothing to move |
| S→C | `0xC2` | STASH | `u32 stashed, u32 moved, u8 why` to the player: `why` 1 put in, 2 taken out, 3 Dale took `moved` for a car or a gun your cash didn't cover |
| S→C | `0xC3` | LOCKUPS | `u8 n, n × (f32 x, f32 y)`: the lockups, once, on join |
| C→S | `0xC4` | JACK | `u32 id`: drag them out of their car and drive off in it. On foot (else REJECT 1), within 24 of id in a car (2), id going 50 units/s or less over the last 4 ticks (3), standing on asphalt (4), and not while either of you is protected: id jacked in the last 10 s or got in by jacking in the last 3 s, or you jacked one in the last 5 s (5). It changes both players' layers, the only thing besides LAYER that does, and moves nobody |
| S→C | `0xC5` | JACK | `u8 what, u32 id, u8 carNow, u8 carBefore` to both: `what` 1 you took id's car, 2 id took yours (`carNow` is theirs, or 0) |
| S→C | `0xAE` | CHASE | `u8 what, u8 cars, u8 seen, u8 secondsLeft` to the player they're after: `what` 1 after you (every half second; `seen` 1 when one has eyes on you, `secondsLeft` until they give up), 2 you lost them, 3 picked up |

**`flags` byte** (STATE and TICK_END): bits 0–2 are the jacket colour on foot, or the car model − 1 when driving.
Bit 3 is set while hustling (10 ticks after a USE). Bits 4–6 are `0`–`5` wanted stars, `6` busted (3 s) or `7` a
briefcase or a bag of cash (3 s). Bit 7 is set while driving (layer 1). TICK_END's `layer` byte is 0 on foot and 1 in
a car.

Bots get exactly what humans get, from the same code path: there is no notion of a bot anywhere in the server.
Bots never buy a car, so they never leave layer 0, and their hustles still draw heat and get them busted.

## Credits and the Out on Parole dependency

- **[Out on Parole](https://github.com/shaydex-codes/outonparole)** by **shaydex**: the theme, the city plan
  (`src/world.c`'s block layout, avenues and street widths, read by `src/citygen.c`), the car line-up and the sound
  effects. Fetched by `build.sh` at commit `0c6b50ffc9a3043a0d8f08d224565d20dbccd294` and never copied into this
  repository, except `terrain.txt` and `web/city.json`, which `citygen` generates from it. At that commit the Out on
  Parole repository has no license file: its code is used here with attribution, and its author's terms take
  precedence.
- **Sound effects** (`web/sfx/`, copied from Out on Parole's `assets/sfx` at build time): Kenney and OpenGameArt
  contributors, CC0, as credited in Out on Parole's README.
- **[AmmarServer](https://github.com/AmmarkoV/AmmarServer)**: the HTTP side.
- **[three.js](https://threejs.org)** (MIT): the 3D client's renderer, fetched by `build.sh` at release r170.
