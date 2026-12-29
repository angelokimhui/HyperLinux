# Custom components

Patches and build recipes for the device-specific pieces HyperLinux ships,
kept in-tree so the build is reproducible and forkable outside this phone.

| Directory | What it is |
|---|---|
| [`mesa/`](mesa/) | Mesa 26.3.3 Turnip/Freedreno built with `-Dfreedreno-kmds=kgsl` for Adreno 830, plus build-time patches and recipe |
