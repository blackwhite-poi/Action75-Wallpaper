# Built-in Atlas D3D12 reuse: original frozen-gate result and owner decision

## Owner decision after the original experiment

On 2026-12-26 the project owner explicitly accepted the measured 33.3047 MiB
steady-private-memory increase in exchange for the single shared-queue candidate's
77.95% P95 switch-latency reduction. This is a documented, narrowly scoped
exception to the original frozen 32 MiB limit for the four exact reviewed
Atlas packages, not a successful original gate. The original benchmark
script and rejection evidence remain unchanged. All other safety, lifecycle,
visual, peak and plateau checks still apply. No external executable, other
official module, or data-only render path receives reuse authority.

R6 integrates the accepted candidate and separately reviewed partial
composition-retirement/stale-fence fixes. Integrated held-out Player acceptance,
full release verification, and any updated measurement must still be
reported independently; the previous research numbers do not prove those
future checks pass.

## Original experiment (before the owner decision)

**NOT RELEASE APPROVED.** The frozen 32 MiB steady-private-memory budget is not satisfied. This local research branch must not be merged or enabled in a product build. Ordinary execution privileges and exact official origin are independent of GPU reuse.

All trials use the same actual published four Atlas packs (afterimage, carrier, folio, tidal-glass), an ordinary medium-token worker in its own Job, 1920×720 hardware readback, 21 rounds (84 scenes / 83 measured transitions per mode, 1 cold scene excluded). Same-permission rebuild is the baseline. The gate script was frozen before testing. Exact frame hashes, key-local changes, unchanged unrelated region, reset, pause, settings/alpha, old/candidate independence, rollback, adapter separation, cross-trust isolation, and private-worker failure recovery are retained. Production process identities were unchanged; temporary worker roots empty after each run.

| Candidate | Rebuild / reuse P95 (ms) | Steady private baseline / reuse (bytes) | Gate |
|---|---:|---:|---|
| One device, per-scene queue/thread | 346.610 / 88.333 | 106762240 / 223043584 | reject |
| Two persistent threads, per-scene queue | 358.270 / 89.883 | 106729472 / 227434496 | reject |
| Two persistent threads and two slot queues | 321.246 / 70.053 | 106536960 / 160747520 | reject |
| Two persistent threads sharing one serialized queue | 319.690 / 70.494 | 106909696 / 141832192 | reject |

Single shared queue improves switch P95 by 77.95% and median by 83.28%. However median private bytes increase by 34,922,496 = 33.3047 MiB, 1.3047 MiB above the frozen cap, so it is **not accepted**. Peak private overlap decreases 215,478,272 → 143,056,896 B, GPU median 52,985,856 → 53,510,144 B and peak 114,622,464 → 76,980,224 B; private plateau final 20 vs previous 20 +36,864 B, GPU zero. Handles 405 and threads 15 remain fixed after first reuse. The original per-scene-queue designs had local allocation +20,480 B each switch; the stable queue candidates remove that slope and materially lower the private plateau. This supports queue churn as a contributor, not proof that every residual byte is caused by the driver. No working-set trimming, altered thresholds, or selective sample discard.

Final single-queue implementation: two stable slots, one serialized queue, fresh scene-owned module state, assets/proof, command list/allocator, target and fence each assignment. Queue submit and nonblocking Present synchronized; host return-fence waits performed on its own scene thread before acquisition so no queue-wide wait is enqueued. Scene retirement waits completion; composition signals its private fence after Present, and uncertain submissions or failed drain retire the group. Actual WARP test validates adapter mismatch, two slot owners sharing queue, third owner rejection, and RemoveDevice terminal lease. Diagnostic concurrent old/new readbacks use independent host queues, preserve exact pixels, and restore candidate baseline before user-input checks. First diagnostic fixture accidentally retained old readback pixels; pilot rejected correctly, fixed fixture only, then reran unchanged worker.

No integrated Player held acceptance was performed; quantitative gate rejected before that stage. Do not claim end-to-end product enablement. Exact official packs can still run in separate normal workers without sandbox. Data-only and external executable policy remain separate.

## Evidence under this worktree (not source-controlled binaries)

- artifacts/actual-reuse-final/hardware-20261226-003152: hardware.log SHA256 EBD4D56ADD4BB658A864601E39632F32D0B57C01B6A193BFA24C24AD00FBAED4; gate.json C3631B7062B4919FBC8C8DEAE889E45AEDCE2AC0C5E4B971691726A4F79C2663.
- artifacts/actual-reuse-persistent/hardware-20261226-003545: hardware.log AC28C1B0A94E3837C0229241B4B086D9CF2E6C8E3B5C045436AF0FD7D4011921; gate.json C948523611F1D1FAC69C0A10DD3A6F7D8544746E4C322AEF0A6E8607627CBCDB; patch A89D6F40C347B70271258089BFF531D2E2227DC5312435E4A4CBD9465923DF6C.
- artifacts/actual-reuse-queues/hardware-20261226-003930: hardware.log 3560FB5C9A6414F6CD98F999CBA9E6ECC23701C47CB71C561355AAE6FD91E2F2; gate.json 687F3F04CC021E837BB6495EBC131A83D195B20687DE8DE6F85654D7294A3D51; patch 209F3C4EA1061AF0BB1BDDB6C7D9570FBA69C031A5D875D1C590D091453094D4.
- artifacts/actual-reuse-single-queue/hardware-20261226-004324: initial failed WARP fixture; production unchanged and zero temp entries.
- artifacts/actual-reuse-single-queue/hardware-20261226-004408: hardware.log 25B4D3ED3B26CB7A973993262616C9C5A3418BD28D977E196E95F10AB5D57086; gate.json E198481C62998FD4F77CB019F0456DE6403DC970C9EFB53ABD3B96C67E4473AA; patch 326B14FDED2979DA5CC9452CD29A26DBB49181587CC3160D615AE44B936A7ED4. Worker binary FBFA360A8A6DDA7049E1BF893578169B2CEC97AB4CFF00DA7CB3B55B562B7268, test E32257875C32A85BE42AD896F4078540547B8D53D7712BC861A4DA2025A9EAD9; actual timed wall 50.618 s with host CPU 2.1–4.7% immediately before measurement.

Reproduction (private test artifacts only; never current production): run action75_builtin_device_lifetime_tests.exe, then action75_builtin_reuse_runtime_tests.exe <exact bundle32 wallpapers-native> 1, then same executable 21 hardware, stdout saved, then builtin_reuse_benchmark_gate.py <hardware.log>. A quantitative gate exit 1 is the expected observed result; do not override it.
