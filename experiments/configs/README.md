workloads for throughput:
- `vr_deciphering.json`
- `spanner_0_deciphering.json`
- `spanner_50_deciphering.json`
- `spanner_90_deciphering.json`
- `iocl_deciphering.json`
workloads for latency:
- `wan_10shards_topo1_skew_evendataplacement.json`
- `wan_10shards_topo1_uniform_evendataplacement.json`
- `wan_10shards_topo2_skew_evendataplacement.json`
- `wan_10shards_topo2_uniform_evendataplacement.json`



### Configs used
**EVAL details from paper**
- shows:
	- EXP1/2: wide area app-level request latency? how does it vary with increased fanout and skew?
	- EXP3: how does max tput of all systems compare and vary with skew?
	- EXP4: e2e application latency?
- setup
	- cloudlab m510s
	- 10 servers, 5 clients
	- 10 shards, 5 way replication
		- each replica is on a different machine
	- wide area:
		- 5 regions
		- each with 2 servers and 1 client
	- clients are closed loop for app-level requests
		- system level operations are issued concurrently to IOCL and sequentially to VR
	- concurrency level = 320 concurrent ops
		- VR: 320 closed loops clients (64 processes per machine, 4 per core)
		- IOCL/Spanner: 320/fanout closed loop clients (f1: 64 ppm/4pc, f4: 16 ppm/1pc, f16: 4ppm/1pc)
	- skew varies alpha: \[0.8, 0.9, 0.99\]
	- fanout varies as \[1, 4, 16\]
- plots
	- EXP 1:
		- CDF with log scale for all leaders distributed in distinct regions, and replicas in distinct regions
	- EXP2:
		- CDF with log scale for all leaders in same region/replicas in distinct regions
	- EXP3:
		- non wide area (same distance between everyone)
	- EXP4: apps
		- higher client load: 5->20 client machines (4 per region) with geographically distributed replicas and non-colocated leaders and wide area
**OSDI26** (EXP1/2)
- `wan_10shards_topo1_skew_evendataplacement.json`
- `wan_10shards_topo1_uniform_evendataplacement.json`
- `wan_10shards_topo2_skew_evendataplacement.json`
- `wan_10shards_topo2_uniform_evendataplacement.json`
- patterns
	- topo1 vs. topo2
		- non-coloated (topo1) vs. colocated leaders (topo2)
		- non-colocated (topo1) = each machine has 1 leader and 4 replicas, all of which are in different regions
		- colocated (topo2) = 5 leaders on 1 machine + 5 leaders on another machine > both machines in same region
	- 10 shards (10 servers)
	- 5-way replication (`fault_tolerance: 2`)
	- 5 clients (5 client machines)
	- most client processes per node is only ever 64
	- 5 regions (1 client per region)
	- 10 million keys, zipfian, benchmark micro, client_wo_replcaement, client_issue_concurrent
	- fanout 1, 4, 16
	- server_load_time 20, 
	- client and server processes pinned to 16 cores
	- experiment length:80 seconds (15s ramp up, 15s ramp down)
	- server_emulate_wan: true
	- commit_hash = `dev/iocl_ct`
	- client_zipf_coefficient
	- USE `wan_10shards_topo1_skew_evendataplacement.json` and `wan_10shards_topo2_skew_evendataplacement.json`!!!!!
**NSDI26** (EXP3)
- `vr_deciphering.json`
- `spanner_0_deciphering.json`
- `spanner_50_deciphering.json`
- `spanner_90_deciphering.json`
- `iocl_deciphering.json`
- patterns:
	- 10 shards (10 servers)
	- 5-way replication (`fault_tolerance: 2`)
	- most client processes per node is only ever 128
	- 5 regions
	- 10 million keys, zipfian benchmark micro, client_wo_replcaement, client_issue_concurrent
	- fanout 1, 4, 16
	- server_load_time 20, 
	- client and server processes pinned to 16 cores
	- experiment length:35 seconds (10s ramp up, 10s ramp down)
	- **server_emulate_wan: false**
	- commit_hash = `new_impl`
	- "client_zipf_coefficient": 0.99
	- "partitioner": "load_balanced"
