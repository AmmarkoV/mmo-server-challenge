# The MMO Server Challenge

**Build any MMO you like, then see how many players its server can hold.**

As the title says, you can literally build any MMO you want (within the rules outlined below).

I will score your entry based on how many bots your server holds for 5 minutes on a single AWS `c6in.2xlarge`, then the **top 5 most performant entries** will go live in the browser for the community to play and rank in a **"fun" round**.

Please don't build something mega-performant that isn't fun, that's not the spirit of this challenge. Make it fast, and make it fun!!

> **Submission deadline: December 26, 2026.** One entry per person. Open a Pull Request adding your entry under `submissions/<game-name>-<github-username>/` (see [How to Submit](#how-to-submit)). Questions? Open a [GitHub Issue](https://github.com/arjaythedev/mmo-server-challenge/issues).

| Read this | For |
|---|---|
| [docs/CORE.md](docs/CORE.md) | **The rules (v1, frozen).** The core contract, what the bots check, scoring, and design notes |
| [docs/PROTOCOL.md](docs/PROTOCOL.md) | The UDP transport (handshake, two lanes, exact datagram layout), core frames, and Tidepool's extension messages |
| [PRD.md](PRD.md) | The full challenge design and the reasoning behind it |

## Challenge Rules

- **Rule freeze:** The v1 rules in [docs/CORE.md](docs/CORE.md) are frozen for this challenge. Any future protocol changes will only apply to a future season and will not break existing v1 submissions.
- **The world:** one shared 10,000 × 10,000 map, 20 ticks a second. No shards or instances: players next to each other always see each other. Splitting the work across threads or processes on the one box is fine. Movement is exact (5 units a tick) so the bots can check every step.
- **Terrain:** optional. Ship a 400 × 400 map of which layers (on foot, in a boat, …) may stand in each 25-unit cell, and the bots load it with `--terrain` and check every step against it; no map means an open world. Layers can be locked behind your game's progress (a bought boat, a level), but the hotspot only lands where every new player can go. Maps must stay connected and mostly open (see [docs/CORE.md → Terrain](docs/CORE.md#terrain)).
- **Visibility:** everyone within 150 units, nobody beyond 155. Players within 50 update every tick (20 Hz); farther ones (50–155) at least 5 times a second (5 Hz).
- **USE:** the generic server-decided action (a loot drop, a catch, a crit), rolled from the published odds in [data/core.json](data/core.json).
- **The hotspot:** a seeded point that jumps 3,000 units every minute. Bots crowd it, which is what makes this hard.
- **The wire format is fixed; how you send it is not.** Pack, batch, thread, and tune however you like (`epoll`, `io_uring`, `sendmmsg`, UDP GSO), short of kernel bypass (no AF_XDP, DPDK, raw sockets, packet-building eBPF, or custom kernels).
- **No special-casing bots:** bots are players. Whatever your server sends a human (including extension messages) must go through the same code path and build as bots.
- **Scoring:** each valid entry gets one official benchmark run: ramp up 1,000 bots a minute until a step fails (plus a 500-bot half-step check), then confirm with a 5-minute hold, stepping down 1,000 until one passes. Your score is the highest count that passes the 5-minute hold. Ties break by lower tick-jitter p99 during the hold, then fewer bytes per player per second. If a step is void due to load-generator lag, it is rerun automatically (and if a void repeats, we add load-generator capacity).
- **The machine:** clean AWS `c6in.2xlarge` (8 vCPU, 16 GB RAM, 12.5 Gbps sustained NIC), Ubuntu 24.04, everything in memory, normal kernel networking. Any language or runtime is allowed.
- **Categories & Fun Round:** **Most Players** (official 5-minute hold leaderboard) and **Best MMO** (community vote). We host the top 5 most performant entries live in the browser (using `crates/bridge` with ~1,000 background bots so the worlds feel alive) for a public community play and voting window. All scores, leaderboard results, and open-source entries are published publicly and featured in the results video.

## How to Submit

**Deadline: December 26, 2026.**

- **One entry per person.** You can keep pushing updates to your PR as many times as you like until the deadline.
- **Browser client required.** Ship a playable browser client in `web/` (with an `index.html`, either committed directly or built into `web/` by `build.sh`). We serve `web/` through `crates/bridge`, which proxies WebSocket ↔ UDP for the core plus your `0xA0–0xFF` extension opcodes.

Open a Pull Request that adds **one folder**, `submissions/<game-name>-<github-username>/`, containing:

| File | Required? | What it does |
|---|---|---|
| `install.sh` | Required | Runs once as `root` on a clean Ubuntu 24.04 box (no language runtimes preinstalled beyond standard OS packages) to install your toolchain and build dependencies (apt, official tarballs, etc.) |
| `build.sh` | Required | Runs on the scoring box as a normal user (non-root) with internet access and a 10-minute timeout. Builds your server (and browser bundle, if applicable) from source; pin dependency versions and do not commit prebuilt binaries |
| `run.sh` | Required | Runs as a normal user (non-root) **in the foreground**. Receives `HOTSPOT_SEED` and `PORT` (default `7000`), and must bind UDP ports `PORT..PORT+15` and answer UDP `HELLO` handshakes within 30 seconds. Restarted fresh for the ramp and for each 5-minute hold or step-down |
| `setup.sh` | Optional | Runs as `root` **after** [ops/tune-linux.sh](ops/tune-linux.sh) for extra `sysctl` tuning only (put package installs in `install.sh`) |
| `web/index.html` | Required | Your playable browser client for the fun round (either committed in `web/` or generated into `web/` by `build.sh`) |
| `terrain.txt` | Optional | Your terrain map, if your game has walls or layers ([docs/CORE.md → Terrain](docs/CORE.md#terrain)). Your server loads it; CI and official runs pass it to the bots with `--terrain` |
| `README.md` | Required | Your game overview, how to play it, language/stack, and the server optimizations you made |
| your source code | Required | Source only. Add a `.gitignore` and do not commit build output (`target/`, `node_modules/`, binaries) |

See [entry/](entry/) for Tidepool's working `install.sh`, `build.sh`, `run.sh`, and `setup.sh`.

**Where your scripts run.** CI and the scoring box check out this repo and run every script from inside your folder (`install.sh` as root, the rest as a normal user in a fresh shell, so a toolchain must land on a path like `/usr/local/bin`, not in `~/.bashrc`). Keep the entry **self-contained**: everything it builds and runs lives in your folder. Don't point at the shared `crates/` or `data/` outside it; copy what you fork.

**Forking Tidepool** takes one copy: put `crates/`, `Cargo.toml`, `Cargo.lock`, `data/` and `web/` in your folder, copy `entry/install.sh`, `entry/build.sh` and `entry/run.sh` next to them (they find the workspace in your folder), and copy `data/tidepool_terrain.txt` to `terrain.txt` so CI gives the bots the same map your server loads. Then make it your game.

### PR Guidelines

1. **Only touch files inside your `submissions/<game-name>-<github-username>/` folder.** Don't modify shared repo files, bot code, or other people's submissions.
2. **Pass the conformance check locally first** (see [Check your server conforms](#check-your-server-conforms)). GitHub Actions CI runs your entry in a clean `ubuntu:24.04` container (stock Ubuntu Server packages such as `curl`, `git` and `python3`, no language runtimes): `install.sh` as root, `build.sh` as a normal user with a 10-minute limit, checks `web/index.html`, starts `run.sh`, and runs `tide-bot --mode check` against it. Your PR must be green to be benchmarked. Once it is, a maintainer adds the `benchmark` label: two fresh AWS boxes (the official `c6in.2xlarge` server and load generator) run the conformance check, the ramp and the 5-minute hold, and the bot posts your score and every step's results as a comment on the PR. Push an improvement and ask for another run any time before the deadline. If this is your first PR to this repo, GitHub holds the CI run until a maintainer approves it, so expect a short wait before the checks start.
3. **One entry per person (one folder per PR).** You can update your PR until **December 26, 2026**.
4. **Open source:** by opening a PR, you license your submission under this repo's [MIT License](LICENSE).
5. **Questions?** Open a [GitHub Issue](https://github.com/arjaythedev/mmo-server-challenge/issues) on this repo.

## What's in this repo

| Piece | Where |
|---|---|
| The core's numbers (world, hotspot, USE odds) | [data/core.json](data/core.json) |
| Shared code: core rules, protocol, UDP transport | [crates/common](crates/common/src) |
| **The bots:** load generator and referee | [crates/bot](crates/bot/src) |
| **Tidepool**, our reference entry (Rust server) | [crates/server](crates/server/src) |
| Tidepool's browser client | [web/](web) |
| WebSocket bridge, so browser clients can speak the core | [crates/bridge](crates/bridge/src) |
| Box tuning (fd limits, sysctl, network queues) | [ops/tune-linux.sh](ops/tune-linux.sh) |
| Reference submission scripts | [entry/](entry) |
| Community submissions | [submissions/](submissions) |

### Tidepool, the reference entry

Tidepool is a top-down fishing MMO built on the core: USE is a crab trap (`T`), the hotspot is a feeding frenzy, and the fishing, shop, boats, and chat ride on extension messages (opcodes `0xA0–0xFF`, which the bots ignore). It's here to prove the core can carry a real game, and to set the baseline. **You're welcome to fork it** and build your game on top, or start from scratch in any language.

**Tidepool's score: 13,000 players** (measured November 30, before terrain maps; it gets re-measured at the official runs). Its 5-minute hold passed with tick jitter of 31 ms (p95) and 35 ms (p99), and 100% of 62.9 million visibility checks. 14,000 and 15,000 pass the ramp but fail the hold. There's plenty of room to beat it, with better server code and with game design choices (spawn points, for one, are each game's call).

## Play Tidepool locally

```bash
./scripts/dev.sh
```

Then open http://127.0.0.1:8090. This builds everything and starts the server on ports 7100–7115 (macOS uses 7000 for AirPlay), the bridge on 8090, and 150 background bots. `BOTS=0 ./scripts/dev.sh` runs it without bots.

**Controls:** WASD to walk and steer · point at the water and click (or press Space) to cast · Space or click to hook, then hold to reel · T to USE · walk up to any fish house to sell, buy boats and open boxes · Enter to chat · mouse wheel to zoom. On phones: thumb stick to move, tap the water to cast, tap to hook, hold to reel.

## Check your server conforms

Before renting AWS or opening a PR, check that your server speaks the core correctly. `tide-bot` is Rust, so whatever language your server is in, you need Rust to build it ([rustup.rs](https://rustup.rs), one command). Then:

```bash
cargo build --release -p tide-bot
```

Official Linux runs use **UDP ports 7000–7015** (on macOS, use `--port 7100` instead because macOS AirPlay binds port 7000). Start your server with `HOTSPOT_SEED=42`, then run:

```bash
./target/release/tide-bot --port 7000 --seed 42 --transport udp --mode check
```

UDP is the default transport for the server, the bots and the bridge (`--transport tcp` switches any of them to TCP). If your game ships a terrain map, add `--terrain <your map file>` (Tidepool: `--terrain data/tidepool_terrain.txt`); the bots check the map first, then every step against it.

It runs **200 bots for 120 seconds** on your own machine and prints every core check with `PASS`, `FAIL`, or `NOT RUN` (a check your server never gave the bots a chance to make, which also fails). It ends with `CONFORMANT` or `NOT CONFORMANT`, and exits `0` or `1`, so it works in CI too.

- `--count` and `--secs` change the size and length, **but `--secs` must be at least 65** (otherwise the 60-second hotspot jump never happens and `hotspot announced` reports `NOT RUN`). Keep the default `--count 200 --secs 120` so enough `USE` actions happen (at least 1,000 samples) for the 5σ odds check to run.
- If nothing answers within 30 s it stops with `NOT CONFORMANT` and says what it tried. Protocol violations print what was wrong (which frame, which field, the values), so you don't have to read the bot's source.
- To run your submission's own scripts locally on macOS, start it with `PORT=7100 HOTSPOT_SEED=42 ./run.sh` from your folder (and stop `scripts/dev.sh` first, which also uses 7100–7115).

**Try your browser client** the way the fun round serves it: with your server on 7100,

```bash
cargo build --release -p tide-bridge
TIDE_SERVER=127.0.0.1:7100 ./target/release/tide-bridge --listen 127.0.0.1:8090 --web submissions/<your-folder>/web --data submissions/<your-folder>/data
```

and open http://127.0.0.1:8090. The bridge serves `web/` at `/`, your `data/` (if any) at `/data/`, and the game as a WebSocket at `/ws` (see [docs/CORE.md → Rules](docs/CORE.md#rules)).

## Run the benchmark

Official runs use ports **7000–7015** (pass `--port 7100` on macOS):

```bash
cargo build --release
HOTSPOT_SEED=42 ./target/release/tide-server --port 7000 --transport udp
```

```bash
./target/release/tide-bot --port 7000 --seed 42 --transport udp --terrain data/tidepool_terrain.txt --mode ramp --start 1000 --step 1000 --step-secs 60 --out results/ramp.json
```

- `--seed` must match the server's `HOTSPOT_SEED`, since the bots check the hotspot's position. Official runs draw a fresh one.
- **`--mode ramp`** adds `--step` bots every `--step-secs`. A step passes if every check holds during its last `--window` seconds (default 45). At the first failing step it drops `--half` bots (default 500), judges once more, and prints the best count.
- **`--mode hold --count N --secs 300`** is the 5-minute confirmation. It ramps up to N at the ramp's pace first, so it sees the same crowd the ramp did. `--warmup instant` connects everyone at once instead (much harsher).
- **Void steps:** if the bot's own loop falls behind, the step is VOID (the load generator's fault) and gets rerun. The exception: a server sending more than 100 KB or 100 datagrams per player per second overloaded it on purpose or not, and the step fails.
- **Exit codes:** `0` valid run, `2` invalid (odds or protocol), `3` void.
- **One bot process per run,** because bots only cross-check bots in the same process. Give the load generator a machine at least as big as the server, in the same network.
- **Tests:** `cargo test --release`.

## What the bots check

They play the core (40% wander, 40% chase the hotspot, 20% stand and USE), know every bot's true position and inputs, and check:

- **Timing:** tick jitter (p95 under 50 ms, p99 under 100 ms), input-to-response latency, missed ticks, dropped players.
- **Movement:** every reported position is exactly where the inputs and the terrain map say, and layers only change when a player asks where the map allows it.
- **Visibility:** near players every tick, far players at least every 4th tick, nobody beyond 155 units, positions exact.
- **USE:** answered within 2 ticks, too-early ones rejected, balances exact, odds within 5σ over the run.
- **The hotspot:** at the seeded position.
- **The transport:** valid frames, datagrams ≤ 1,400 bytes.
- **Rule-breaking:** every few minutes each bot deliberately sends `USE` before its 1-second cooldown and checks that the server answers with `REJECT(0x03, 15)`, and `LAYER` to a layer its cell doesn't allow, expecting `REJECT(0x04, 16)`. On a map with locked layers, some bots ask for a locked layer where the cell allows it, expecting `REJECT(0x04, 17)`. (Dropping a client on a malformed core frame is also a rule, but it's checked in review: the bots never send one.)

## Official box setup

```bash
sudo ./ops/tune-linux.sh
```

Run it on the server and on the load generator. It raises the file-descriptor limit to 1,000,000, deepens the network queues and UDP buffers, and turns on packet steering only when the network card has fewer queues than cores.
