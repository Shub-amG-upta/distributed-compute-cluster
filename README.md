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

On macOS, run `ulimit -n 4096` before the end-to-end scripts (the default limit of 256 open files is too low for the connection stress test), and clone outside `/tmp` (macOS resolves `/tmp` to `/private/tmp`, which changes the paths the scheduler logs).

## Running the cluster

Start the scheduler first, then one or more workers, then clients. Workers and clients find the scheduler by UDP broadcast on the discovery port; the IP and port on their command line are only a fallback.

### Scheduler

```sh
./scheduler <port> <FIFO|PRIORITY> [-discovery-port <port>]
```

| Argument | Meaning |
|---|---|
| `<port>` | TCP port for workers and clients |
| `FIFO` / `PRIORITY` | Scheduling algorithm. FIFO starts jobs strictly in submission order; PRIORITY goes by priority (1 first) with aging every 10 s |
| `-discovery-port <port>` | UDP discovery port (default `9999`) |

### Worker

```sh
sudo ./worker [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> [-gpu <num>] [-discovery-port <port>]
```

| Argument | Meaning |
|---|---|
| `<scheduler_ip> <scheduler_port>` | Fallback address, used only if discovery gets no reply |
| `-cores <num>` | Cores offered to the scheduler (clamped to the machine's real count) |
| `-ram <MB>` | RAM offered to the scheduler (clamped to the machine's real RAM) |
| `-gpu <num>` | GPUs offered (a counter, default 0) |
| `-discovery-port <port>` | UDP discovery port (default `9999`), must match the scheduler's |

Run it with `sudo` so jobs are sandboxed as `nobody`. Without root it prints a warning and runs jobs without dropping privileges.

Commands typed on the worker's stdin:

| Command | What it does |
|---|---|
| `drain` | Stop taking new jobs, finish the running ones, then exit (Ctrl+C does the same) |
| `status` | Print the worker's current jobs |

Environment variables:

| Variable | Meaning |
|---|---|
| `OSN_CACHE_DIR` | Folder for cached binaries (default `./cache`). Give each worker on the same machine its own |
| `OSN_CACHE_SIZE_MB` | Cache size limit in MB (default 512). Least recently used binaries are evicted above it |

### Client

```sh
./client [<scheduler_ip> <scheduler_port>] [-user <username>] [-discovery-port <port>]
```

| Argument | Meaning |
|---|---|
| `<scheduler_ip> <scheduler_port>` | Fallback address, used only if discovery gets no reply |
| `-user <username>` | Log in with this name and skip the prompt |
| `-discovery-port <port>` | UDP discovery port (default `9999`), must match the scheduler's |

A username is 1 to 31 characters from letters, digits, `_`, `-` and `.`. Without `-user` the client asks for one, and asks again if it is invalid. Run the client on the scheduler's machine (or a shared filesystem): the scheduler reads the job's binary from the path you give.

## Client commands

After logging in you get a `client>` prompt. `[Event]` lines (job started, completed, failed, cancelled, worker SUSPECTED/DEAD, and so on) for your own jobs appear at any time, even while the prompt is idle.

| Command | What it does |
|---|---|
| `nodes` | List every worker: ID, state, free/total cores, RAM and GPUs, running jobs, CPU load |
| `submit <binary> <flags>` | Submit a job (flags below). Replies with the Job ID |
| `status <job_id>` | Job state, user, worker, attempt. Running jobs show live RAM, page faults, CPU time and the latest checkpoint; finished jobs show the diagnosis and peak RAM |
| `logs <job_id>` | Print the job's output so far (the scheduler keeps the last 64 KB) |
| `logs <job_id> -f` | Follow the output live until the job ends or you press Ctrl+C (which returns to the prompt) |
| `cancel <job_id>` | Cancel a QUEUED, WAITING or RUNNING job |
| `migrate <job_id>` | Move a RUNNING job to another worker. It gets SIGTERM, then SIGKILL 2 s later, and resumes from its last checkpoint |
| `crons` | List cron templates: id, interval, runs so far, user, command |
| `cancel-cron <template_id>` | Stop a cron template's future runs (jobs already queued or running are left alone) |
| `help` | List the commands |
| `exit` / `quit` | Leave the client (Ctrl+D also works) |

If the connection drops, the client rediscovers the scheduler, reconnects and logs in again with the same name without prompting.

### `submit` flags

```
submit <binary> -cores N -ram MB -time S -prio 1-3 [-gpu N] [-preemptible] [-group G] [-every S] [-depends-on 1,2,g3]
```

`<binary>` is either a path (`./tests/bin/hello`, resolved to an absolute path, read by the scheduler, hashed and sent to the worker, then cached there) or a bare command name found in PATH (`ls`), which the worker runs by name with no transfer. Flags can come in any order.

| Flag | Required | Meaning |
|---|---|---|
| `-cores N` | yes | Cores the job reserves on its worker |
| `-ram MB` | yes | RAM the job reserves, and its memory limit; the job is killed if it goes over |
| `-time S` | yes | Wall-clock time limit in seconds; the job is killed and reported as `Wall-clock timeout exceeded` |
| `-prio 1-3` | yes | Priority, 1 highest, 3 lowest |
| `-gpu N` | no (default 0) | GPUs the job reserves |
| `-preemptible` | no | A priority 1 job that finds no room may kill this job to make space. The job goes back to the queue without losing an attempt |
| `-group G` | no | Put the job in group `G` (a positive integer) |
| `-depends-on LIST` | no | Comma-separated job IDs and groups (`g3` = every job in group 3 at submit time). The job waits until all of them COMPLETE, and is cancelled if any of them fails or is cancelled |
| `-every S` | no | Register a cron template instead of a job: a copy is submitted now and then every `S` seconds. Replies with a template ID. Cannot be combined with `-depends-on` |

### Example session

```
$ ./client -user lordz
[Client] Connected to Scheduler.
Logged in as lordz.

client> nodes
client> submit ./tests/bin/hello -cores 1 -ram 256 -time 10 -prio 2
[Client] Job submitted.
[Client] Job ID assigned: 1
[Event] Job 1 RUNNING on Worker 1001.
[Event] Job 1 COMPLETED successfully.
client> logs 1
client> submit ./tests/bin/hello -cores 1 -ram 256 -time 10 -prio 2 -depends-on 1 -group 3
client> submit ./tests/bin/ticker -cores 1 -ram 256 -time 30 -prio 3 -preemptible
client> logs 3 -f
client> submit ./tests/bin/ckpt_counter -cores 1 -ram 256 -time 120 -prio 2
client> migrate 4
client> submit ./tests/bin/hello -cores 1 -ram 64 -time 5 -prio 2 -every 30
client> crons
client> cancel-cron 1
client> status 4
client> exit
```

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