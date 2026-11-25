<p align="center">
  <img src="docs/Logo.png" alt="KEYSTONE logo" width="720">
</p>

# KEYSTONE

### Faster access to high-value records without replacing the systems that already store them.

[![C](https://img.shields.io/badge/C-11-blue.svg)](https://en.wikipedia.org/wiki/C11_(C_standard_revision))
[![SIMD](https://img.shields.io/badge/SIMD-SSE4.2%20%7C%20AVX%20%7C%20AVX2%20%7C%20AVX--512%20%7C%20AMX-black.svg)](https://en.wikipedia.org/wiki/Advanced_Vector_Extensions)
[![Parallel](https://img.shields.io/badge/Parallel-OpenMP-green.svg)](https://www.openmp.org/)
[![Platform](https://img.shields.io/badge/Platform-Linux-success.svg)](https://www.kernel.org/)
[![License](https://img.shields.io/badge/License-SRSL--1.0-lightgrey.svg)](LICENSE)
[![CITADEL Federation](https://img.shields.io/badge/CITADEL%20Federation-Phases%200--7%20Implemented-brightgreen.svg)](docs/architecture/federation_ingest.md)

**KEYSTONE is a high-performance indexing, ingestion, search, and intelligence acceleration engine for large-scale distributed systems.** It runs as a standalone acceleration layer, powers the [CITADEL OS](https://github.com/SWORDIntel/CITADEL) federation intelligence fabric, and feeds structured data directly into [QIHSE](https://github.com/SWORDIntel/QIHSE).

It is designed to make existing infrastructure work harder: eliminate search and triage bottlenecks, process multi-gigabyte streams without on-disk inflation, correlate telemetry across rolling windows, match historical failure patterns on target silicon (CUDA, Intel AMX, AVX-512, AVX2), and provide explainable decision evidence to hypervisor controllers.

> **Governing Architectural Principle:**  
> *"KEYSTONE may recommend, rank, correlate, predict, and accelerate. It must not silently become authoritative."*  
> QIHSE = truth / consensus / leases / fencing; KEYSTONE = acceleration / indexing / intelligence; CITADEL / Xen = policy & hypervisor execution.

**You do not have to adopt the whole stack.** KEYSTONE's search, ingestion, archive, trigram (`tgrep`), vector engine, and federation intelligence modules can be used independently where they make sense.

[Business benefits](#why-keystone) · [What it does](#what-keystone-does) · [How it fits](#how-it-fits) · [Measured results](#measured-results) · [Quick start](#quick-start) · [Technical docs](docs/README.md)

---

## Why KEYSTONE

Large data systems and cloud control planes often accumulate cost and latency in places that are difficult to see on a storage invoice: repeated lookup work, duplicated indexing logic, slow batch processing, underused CPU vector units, and expensive preprocessing before useful records can even be queried.

KEYSTONE targets that layer.

| Operational problem | KEYSTONE response |
|---|---|
| **Large datasets become slower and more expensive to search** | Adaptive indexed lookup and monotonic timeline indexing reduce retrieval time to sub-microsecond scales. |
| **Existing CPU & accelerator hardware is underused** | Runtime CPUID calibration dispatches execution across Scalar, SSE4.2, AVX2, AVX-512, Intel AMX (`_tile_dpbssd`), and NVIDIA CUDA. |
| **Autonomous schedulers make opaque or brittle decisions** | Two-tier hybrid planner separates non-negotiable hard constraints from soft objectives, emitting fully explainable recommendation bundles (`keystone_explain_t`). |
| **Raw, compressed, or dirty data takes too much preprocessing** | Ingestion pipelines stream `.tar.zst` archives with zero disk inflation, extract 24-bit inverted trigrams, and parse dirty tokens close to memory. |
| **Distributed nodes experience split-brain or stale writes** | Monotonic Hybrid Logical Clocks (HLC), fencing epoch verification, and deterministic conflict resolution (Epoch $\succ$ Generation $\succ$ HLC). |
| **Multi-tenant queries risk leaking metadata** | Mandatory Access Control (clearance levels and compartment masks) enforces zero metadata leakage (`KEYSTONED_STATUS_DENIED`). |
| **Replacing the primary database is too disruptive** | KEYSTONE sits beside existing systems (or QIHSE) as an evidence and indexing layer rather than requiring an all-or-nothing database migration. |

---

## What KEYSTONE Does

KEYSTONE combines focused capabilities behind one native library and modular daemon suite:

| Capability | Practical purpose |
|---|---|
| **Federation wire ingest & deduplication** | Packed 124-byte wire envelope with CRC32 integrity, deduplication ring, tombstone masking, and atomic checkpoint persistence. |
| **Exact identity directory** | $O(1)$ collision-safe open-addressing table mapping 128-bit UUIDs to active generation, epoch, and state. |
| **Monotonic temporal timeline** | Monotonic Hybrid Logical Clock (HLC) index with 80-byte entries and binary range, object-scoped, reverse, and bucket-aggregation queries. |
| **Service daemon mode (`keystoned`)** | Standalone unprivileged daemon over `0700` Unix domain sockets with binary IPC, multi-client poll concurrency, and atomic generation pointer swapping. |
| **Security context partitioning** | Clearance levels (Unclassified to Top Secret) and 64-bit compartment bitmasks with zero metadata leakage. |
| **Topology graph cache** | Read-optimized in-memory graph cache (`RUNS_ON`, `ATTACHED_TO`, `DEPENDS_ON`, `SHARES_FAILURE_DOMAIN`) with neighborhood expansion and blast-radius tracing. |
| **Two-tier hybrid query planner** | Tier 1 boolean constraint pruning (security, CPU ISA, RAM, anti-affinity) and Tier 2 weighted soft ranking (RAM, CPU, thermals, NUMA). |
| **Streaming telemetry & anomalies** | Online Welford statistics over 1m/5m/15m/1h/24h rolling windows with static threshold alarms and $|z| \ge 3.0$ outlier detection. |
| **Silicon incident similarity** | 64-dim normalized failure embeddings with multi-tier silicon dispatch (CUDA, Intel AMX, AVX-512, AVX2, Scalar reference) for advisory mitigations. |
| **Federated query coordinator** | Multi-node registry, health monitoring, distributed conflict resolution, monotonic timeline multi-way merge, and partial-result resilience. |
| **Grounded AI/RAG context packs** | Constrained retrieval endpoint extracting citation-backed context packs (`keystone_context_pack_t`) with cryptographic model governance (SHA-256 validation). |
| **Trigram content indexing (`tgrep`)** | Inverted 24-bit direct directory text index delivering 100x+ sub-linear candidate rejection with parallel build and standalone CLI (`bin/tgrep`). |
| **Vector similarity engine** | LSH coarse indexing and SIMD distance kernels for 384-dim float32 embeddings with 8-level graceful fallback. |
| **Archive-aware processing** | High-throughput streaming and search over `.tar.zst` archives with persistent `.idx.json` sidecars and pipelined ring-buffer decompression. |
| **Analysis custody records** | Content-addressed `keystone.analysis.custody.v1` evidence binding binary, tool commits, envelope, and output SHA-256 digests (`include/keystone_custody.h`, `python/keystone_qihse_feed/{custody,index}.py`) with MAC-enforced verdict re-anchoring. |

---

## How It Fits

```mermaid
flowchart LR
    A["Existing Infrastructure\nQIHSE · Telemetry · Hosts · VMs"] --> I

    subgraph KS["KEYSTONE Federation & Intelligence Acceleration Layer"]
        I["Canonical Wire Ingest\n124B Envelope · CRC32 · Dedup Ring"] --> IDX["Dual Indexing Engine\nExact Identity O(1) · Monotonic Temporal O(log N)"]
        I --> TEL["Streaming Telemetry Engine\nRolling Windows (1m..24h) · Online Statistics"]
        TEL --> ANOM["Multi-Stage Anomaly Detection\nStatic Thresholds + |z| >= 3.0 Outliers"]
        ANOM --> VEC["Silicon Incident Similarity\nCUDA · AMX _tile_dpbssd · AVX-512 · AVX2 · Scalar"]
        IDX & TEL & ANOM & VEC --> PLAN["Two-Tier Hybrid Planner & RAG Engine\nHard Boolean Pruning + Soft Objective Ranking"]
    end

    PLAN --> REC["Explainable Recommendation Bundles\nkeystone_recommendation_t + keystone_explain_t"]
    REC --> CITADEL["CITADEL Control Plane / Hypervisor\nVerifies Fencing Lease · Executes Hypercalls"]
    REC --> QIHSE["QIHSE Consensus Bus\nAuthoritative System of Record (Truth)"]
```

The design is strictly database- and hypervisor-adjacent. KEYSTONE accelerates the path between high-volume telemetry and explainable decisions without becoming an unvetted execution authority.

For complete architectural specifications, see the [technical documentation](docs/README.md).

---

## Measured Results

Performance figures are host- and load-dependent; canonical recorded runs live in
[`benchmarks/FEDERATION_BENCHMARK.md`](benchmarks/FEDERATION_BENCHMARK.md) (federation suite,
2026-09-20 host) and [`docs/BENCHMARK_RESULTS.md`](docs/BENCHMARK_RESULTS.md) (core engine).

### 1. Ingestion & Dual Indexing (federation suite, 2026-09-20 host)
- **Federation Ingestion & Deduplication**: 5.04M events/sec (198 ns/event) with 100% duplicate rejection and CRC32 verification.
- **Exact Identity Directory Lookup**: 3.77M lookups/sec (p50 171 ns) in $O(1)$ open-addressing table.
- **Monotonic Temporal Range Search**: 1.39M queries/sec (p50 574 ns) with branchless binary bounding.
- A 2026-09-28 audit re-run on a loaded PVE container measured lower absolute numbers
  (e.g. temporal p50 920 ns) with no code regression — see
  [`docs/plans/KEYSTONE_FEDERATION_ALIGNMENT_AUDIT_2026-09-28.md`](docs/plans/KEYSTONE_FEDERATION_ALIGNMENT_AUDIT_2026-09-28.md).

### 2. Algorithmic Key Search
On an **Intel Xeon E5-2407** (2.2GHz):
- Standard binary search (1M rows): 2,016,334 lookups/s (415 ns)
- **KEYSTONE anchor search (1M rows)**: **3,510,610 lookups/s (218 ns)** — **1.74× higher throughput, 47% lower latency**.

### 3. Vector Similarity Engine (384-dim Float32)
- **100,000 vectors (AVX + LSH)**: 423 queries/sec (2.36 ms/query) — **30.8× faster than NumPy brute force**.

### 4. Parallel Trigram Construction (1GB Text Corpus)
- **Parallel builder (`tgrep`)**: **22.31 seconds** vs 148.62 seconds single-threaded (**6.7× speedup**, 46 MB/s throughput, 957M postings).

---

## Current State

KEYSTONE's local test suite is green: **18 / 18 binaries pass** under `make check`
(2026-09-28; includes the 2026-09-28 temporal-loader overflow fix and persistence-corruption
tests). Local green ≠ production verified: as of 2026-09-28 exactly **one consumer path is
live-verified** (the audit-journal feed against the production fleet); `keystoned` is not
deployed and the federated query coordinator has no network transport yet. Full per-criterion
status against the CITADEL upgrade brief:
[`docs/plans/KEYSTONE_FEDERATION_ALIGNMENT_AUDIT_2026-09-28.md`](docs/plans/KEYSTONE_FEDERATION_ALIGNMENT_AUDIT_2026-09-28.md).

**All 8 CITADEL Federation Intelligence Upgrade phases are implemented and locally tested:**
- [x] **Phase 0**: Federation wire envelope, CRC32, dedup ring, tombstone registry, atomic checkpoints.
- [x] **Phase 1**: Exact identity directory ($O(1)$), monotonic HLC temporal timeline index ($O(\log N)$).
- [x] **Phase 2**: Security-aware native service daemon (`bin/keystoned`), restricted `0700` Unix socket, MAC clearance/compartment checks, atomic generation publication.
- [x] **Phase 3**: Topology graph cache (`RUNS_ON`, `DEPENDS_ON`, etc.), two-tier hybrid planner (Tier 1 boolean pruning, Tier 2 weighted soft ranking), explainable recommendation bundles.
- [x] **Phase 4**: Streaming telemetry ring buffers, rolling feature windows (1m..24h), online Welford statistics, multi-stage deterministic anomaly engine ($|z| \ge 3.0$).
- [x] **Phase 5**: 64-dim normalized incident vector embeddings, multi-tier silicon dispatch (NVIDIA CUDA, Intel AMX `_tile_dpbssd`, AVX-512, AVX2, Scalar CPU reference), advisory mitigations.
- [x] **Phase 6**: Federated distributed query coordinator, node health and latency tracking, conflict resolution (Epoch $\succ$ Generation $\succ$ HLC), multi-way monotonic merge, partial-result degradation.
- [x] **Phase 7**: Constrained AI/RAG context retrieval endpoint, explicit citations (`keystone_citation_t`), cryptographic model governance (SHA-256 weight validation).

See [`docs/STATUS_SUMMARY.md`](docs/STATUS_SUMMARY.md) and [`ROADMAP.md`](ROADMAP.md) for full details.

---

## Quick Start

### Automated Hardware Installation & Provisioning (Recommended)
KEYSTONE includes an automated host installer that detects supported CPU ISA extensions, OpenMP, Fortran, CUDA, and libarchive/libzstd. On Debian or Ubuntu it installs missing build packages through `apt-get`; a CUDA backend is enabled only when `nvcc` compiles a probe kernel. It auto-probes local QIHSE installations for cluster bridge integration, performs a clean host build, installs binaries and libraries under its configurable prefix, and enables and starts the `keystoned.service` systemd daemon. On E5-2470 v2, automatic ISA selection enables SSE4.1 and AVX; SSE4.2 remains opt-in after a measured trigram regression on that CPU. See the build modes guide for named ISA profiles and override flags.

```bash
# Automated hardware detection, build, and systemd service installation
sudo make install-host
# or directly:
sudo ./scripts/install_keystone.sh

# Non-destructive dry-run preview:
./scripts/install_keystone.sh --dry-run

# Confirm the installed daemon:
systemctl is-active keystoned
systemctl status keystoned --no-pager
```

### Manual Build & Run Test Suite
```bash
git clone https://github.com/SWORDIntel/KEYSTONE.git
cd KEYSTONE
make clean
make check    # Runs the core, federation, service, and ISA test suites
```

### Start `keystoned` Service Daemon
```bash
make bin/keystoned
bin/keystoned -s /run/keystone/keystoned.sock -d
```

### Fast Content Search with `tgrep`
```bash
make bin/tgrep
bin/tgrep -i -n "keystone_federation" src/ include/
```

### Run Benchmarks
```bash
make benchmarks
./benchmarks/dsmil_benchmark
./benchmarks/trigram_benchmark
```

For detailed build switches, see [`docs/BUILD_MODES.md`](docs/BUILD_MODES.md). For integration guidelines, see [`docs/INTEGRATION.md`](docs/INTEGRATION.md).

---

## Documentation Map

| Area | Documentation |
|---|---|
| **Overview & Map** | [`docs/README.md`](docs/README.md) |
| **Technical Overview** | [`docs/TECHNICAL_OVERVIEW.md`](docs/TECHNICAL_OVERVIEW.md) |
| **Status Summary** | [`docs/STATUS_SUMMARY.md`](docs/STATUS_SUMMARY.md) |
| **Build Modes** | [`docs/BUILD_MODES.md`](docs/BUILD_MODES.md) |
| **Integration Guide** | [`docs/INTEGRATION.md`](docs/INTEGRATION.md) |
| **Benchmark Results** | [`docs/BENCHMARK_RESULTS.md`](docs/BENCHMARK_RESULTS.md) |
| **Accelerator Contract** | [`docs/ACCELERATOR_CONTRACT.md`](docs/ACCELERATOR_CONTRACT.md) |
| **Federation Wire Ingest** | [`docs/architecture/federation_ingest.md`](docs/architecture/federation_ingest.md) |
| **Index Generations** | [`docs/architecture/index_generations.md`](docs/architecture/index_generations.md) |
| **Security Partitioning** | [`docs/architecture/security_partitioning.md`](docs/architecture/security_partitioning.md) |
| **Temporal Timeline** | [`docs/architecture/temporal_index.md`](docs/architecture/temporal_index.md) |
| **Exact & Temporal Co-Execution**| [`docs/architecture/exact_and_temporal_indexing.md`](docs/architecture/exact_and_temporal_indexing.md) |
| **Topology Graph Cache** | [`docs/architecture/topology_index.md`](docs/architecture/topology_index.md) |
| **Hybrid Query Planner** | [`docs/architecture/hybrid_query.md`](docs/architecture/hybrid_query.md) |
| **Recommendation Engine**| [`docs/architecture/recommendation_engine.md`](docs/architecture/recommendation_engine.md) |
| **Streaming Telemetry & Anomalies**| [`docs/architecture/telemetry_and_anomaly_engine.md`](docs/architecture/telemetry_and_anomaly_engine.md) |
| **Silicon & Incident Similarity** | [`docs/architecture/silicon_and_incident_similarity.md`](docs/architecture/silicon_and_incident_similarity.md) |
| **Federated Query Coordinator** | [`docs/architecture/federated_query_routing.md`](docs/architecture/federated_query_routing.md) |
| **AI/RAG Context & Governance** | [`docs/architecture/rag_context_and_model_governance.md`](docs/architecture/rag_context_and_model_governance.md) |
| **QIHSE Stream Contract** | [`docs/architecture/qihse_stream_contract.md`](docs/architecture/qihse_stream_contract.md) |
| **`keystoned` Daemon** | [`docs/architecture/keystoned.md`](docs/architecture/keystoned.md) |

---

## What KEYSTONE Is Not

KEYSTONE is not:
- an authoritative consensus cluster (that is QIHSE);
- a hypervisor controller or hypercall dispatcher (that is CITADEL / Xen);
- an ORM or generic dashboard platform.

It supplies fast, bounded, explainable evidence and intelligence to components that own those responsibilities.

---

## License

**SWORD Restricted Source Licence (SRSL-1.1).** Non-commercial uses are expressly listed; internal business use and other non-permitted uses require a separate executed Commercial Agreement. See [LICENSE](LICENSE) and [licensing notes](docs/LICENSING.md). SRSL-1.0 copies retain previous terms. Third-party licences remain applicable.

---

<div align="center">

**KEYSTONE**  
Fast retrieval. Silicon acceleration. Explainable intelligence.

</div>
