# TODO / Proposal State Index

Status: active TODO index

This index links only to records with remaining implementation, evidence, or
surface-design work. Completed branches and rationale-only proposals are
deleted; durable behavior belongs in API and design documentation.

## Remaining Records

| Area | Record | Gate |
|---|---|---|
| Database | `todo/db_remaining.md` | COPY demand |
| io_uring/socket | `todo/io_uring_remaining.md` | Capability, benchmark, or profiling evidence |
| JSON | `todo/json_remaining.md` | Benchmark, toolchain, or user demand |
| Toolchains | `todo/compiler_workarounds.md` | Supported compiler point release or release sweep |
| HTTP client | `docs/http-client-reactor-plan.md` | Persistent-reactor state-machine review |
| Direct-file flow | `docs/io_uring_direct_file_flow_design.md` | Branching/recovery use case or compensated-CQE benchmark evidence |
| Public naming | `docs/naming-audit.md` | Component-local rename or split |
| Root-document follow-up | `todo/root_doc_claims_to_triage.md` | Concrete user or release requirement |
| Performance | `docs/performance-hot-path-proposal.md` | Profiling and same-machine evidence |

## Selection Rules

- There is no current P1 implementation branch.
- Do not turn a deferred item into a branch until its stated gate is satisfied.
- Do not recreate completed proposal files as rationale-only documents.
- Release verification is tracked by `docs/release-checklist.md`, not as an
  implementation TODO.
