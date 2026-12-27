"""Frozen quantitative gate for native Builtin Atlas same-permission A/B.
Read the direct runtime driver's CSV without executing a test or writing source.
Cold samples (i=0 per mode) excluded from latency and plateau comparison.
"""
import argparse
import math
from pathlib import Path
import statistics
import json

MIB=1024*1024
PACKS=("afterimage","carrier","folio","tidal-glass")


def quantile(values, q):
    values=sorted(values)
    return values[math.ceil(len(values)*q)-1]


def check(log):
    by_mode={"rebuild":[],"reuse":[]}
    for line in log.read_text(encoding="utf-8-sig").splitlines():
        if not line.startswith(("reuse,","rebuild,")):continue
        parts=line.split(",")
        if len(parts)!=13:raise ValueError(f"Unexpected sample columns: {len(parts)}")
        mode,index,pid,created,ms,private,peak_private,local,nonlocal_,peak_local,peak_nonlocal,idle,key=parts
        # Handle exact CSV fields; no frame/timing names inferred from log text.

        r=dict(index=int(index),pid=int(pid),created=int(created),ms=float(ms),private=int(private),peakPrivate=int(peak_private),
               gpu=int(local)+int(nonlocal_),peakGpu=int(peak_local)+int(peak_nonlocal),idle=idle,key=key)
        by_mode[mode].append(r)
    return by_mode


def summarize(rows):
    data=rows[1:]
    med=lambda key:statistics.median(r[key] for r in data)
    return {"count":len(data),"p50Ms":med("ms"),"p95Ms":quantile([r["ms"] for r in data],.95),
            "privateMedianBytes":med("private"),"privatePeakBytes":max(r["peakPrivate"] for r in data),
            "gpuMedianBytes":med("gpu"),"gpuPeakBytes":max(r["peakGpu"] for r in data),
            "privateTailDelta":statistics.median(r["private"] for r in data[-20:])-statistics.median(r["private"] for r in data[-40:-20]),
            "gpuTailDelta":statistics.median(r["gpu"] for r in data[-20:])-statistics.median(r["gpu"] for r in data[-40:-20])}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log",type=Path)
    args=parser.parse_args()
    modes=check(args.log)
    baseline,candidate=modes["rebuild"],modes["reuse"]
    if len(baseline)!=len(candidate) or len(candidate)<81:
        raise ValueError("Need at least 80 measured paired transitions")
    for mode in modes.values():
        if [r["index"] for r in mode]!=list(range(len(mode))):raise ValueError("nonconsecutive observation")
    base,new=summarize(baseline),summarize(candidate)
    variants={p:{"rebuildP95Ms":quantile([r["ms"] for r in baseline[1:] if r["index"]%4==i],.95),
                 "reuseP95Ms":quantile([r["ms"] for r in candidate[1:] if r["index"]%4==i],.95)}
              for i,p in enumerate(PACKS)}
    improvement=1-new["p95Ms"]/base["p95Ms"]
    checks={
        "p95ImprovementAtLeast25Percent":improvement>=.25,
        "eachVariantP95NoMoreThan5PercentSlower":all(v["reuseP95Ms"]<=1.05*v["rebuildP95Ms"] for v in variants.values()),
        "pixelParity":all((a["idle"],a["key"])==(b["idle"],b["key"]) for a,b in zip(baseline,candidate)),
        "singleReusableProcess":len({(r["pid"],r["created"]) for r in candidate})==1,
        "rebuildDistinctProcesses":len({(r["pid"],r["created"]) for r in baseline})==len(baseline),
        "medianPrivateIncreaseAtMost32MiB":new["privateMedianBytes"]<=base["privateMedianBytes"]+32*MIB,
        "peakPrivateIncreaseAtMost32MiB":new["privatePeakBytes"]<=base["privatePeakBytes"]+32*MIB,
        "privatePlateauTail20VsPrevious20":new["privateTailDelta"]<=max(4*MIB,.05*new["privateMedianBytes"]),
        "medianGpuIncreaseAtMost64MiB":new["gpuMedianBytes"]<=base["gpuMedianBytes"]+64*MIB,
        "peakGpuIncreaseAtMost64MiB":new["gpuPeakBytes"]<=base["gpuPeakBytes"]+64*MIB,
        "gpuPlateauTail20VsPrevious20":new["gpuTailDelta"]<=max(8*MIB,.05*new["gpuMedianBytes"]),
        "workerGpuSamplesAvailable": "memory_sampled=1" in args.log.read_text(encoding="utf-8-sig") and base["gpuPeakBytes"]>0 and new["gpuPeakBytes"]>0,
    }
    print(json.dumps({"baseline":base,"reuse":new,"variantP95":variants,"improvement":improvement,"checks":checks,
                      "quantitativeGatePassed":all(checks.values())},indent=2))
    return 0 if all(checks.values()) else 1


if __name__=="__main__":raise SystemExit(main())
