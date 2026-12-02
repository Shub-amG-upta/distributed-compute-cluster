# OSN Distributed Compute Cluster

Course project: a compute cluster in C over TCP, made of three programs (`scheduler`, `worker`, `client`). The full assignment is in `docs/spec.md`. The team handbook starts at `docs/00-base.md`.

# AI-usage link
## overall understanding-https://claude.ai/share/9edad738-cb6d-42a3-86b2-ad02b99b1aca
## a-https://claude.ai/share/d4427273-50c9-4b4a-a42b-49191f51a3d2
## b-https://claude.ai/share/9a59c654-aad7-4165-bc56-c93f2d81c9dc
## c-https://claude.ai/share/97bcb621-5b33-4b17-8451-f1d5c3d60b7c

## Build and test

```sh
make            # builds ./scheduler ./worker ./client (each once its src/<prog>/main.c exists)
make test       # unit tests + C/Python protocol cross-check
make progs      # test job programs -> tests/bin/
make testbin    # copies them to /tmp/osn_testbin (for running the worker under sudo)
make clean
```

Works on Linux and macOS (`cc`/clang, GNU make 3.81+, Python 3 for the test fakes).

## Layout

| Path | What |
|---|---|
| `common/` | Code shared by all three programs: types, protocol, framing, messages, logging, networking, SHA-256 |
| `src/scheduler/` | Scheduler sources (Track A: networking and clients; Track B: scheduling brain) |
| `src/worker/` | Worker sources (Track C) |
| `src/client/` | Client sources (Track A) |
| `tests/unit/` | C unit tests (`check.h` macros) |
| `tests/fakes/` | Python protocol codec and fake peers for testing |
| `tests/golden/` | Encoded sample messages proving the C and Python codecs agree |
| `tests/progs/` | Test job programs (hello, ticker, segv, leak, ckpt_counter, ...) |
| `mk/track-*.mk` | Per-track test and tool targets |

## Branches

| Branch | Contents |
|---|---|
| `main` | Day 0 contracts plus the merges M1, M2 and M3 |
| `track-a` | Wire, client and intake |
| `track-b` | Scheduler brain |
| `track-c` | Worker runtime |
