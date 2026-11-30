# FM-1CeptionBridge firmware (phase 1)

Scaffold for a Felucca-lineage app. Not built in CI yet.

## Identity

Package header must spell `FM-1_902` (see `version.h`). USB name target:
`FM-1CeptionBridge`.

## Build (dev package)

Requires sibling checkout **`FM1ShrubOS`**, Docker image **`shrub-jl:1`**, and
`~/.jieli/toolchain` (same as SHRUB).

```bash
cd fm1-bridge
make package          # build/FM-1CeptionBridge_DEV.fwsc
```

**Retail / SHRUB installs:** `make mupgrade-package` — embeds boot + loader from official
M-VAVE stock. By default uses FM-1Ception’s Cloud library  
`~/Library/Application Support/Xfer Records/FM-1Ception/Firmware/Cloud/FM-1.fwsc`  
(V16 in your install). **Do not** commit that file to git; ship only `FM-1CeptionBridge_*` built locally.

## Firmware tree

| Path | Role |
|------|------|
| `firmware/app/main.c` | Bridge loop: M-UPGRADE step 1, Ception HELLO stub |
| `firmware/app/ception.c` | `F0 7D 43 42` (vault TODO) |
| `link/`, `loader/` | Symlinks into FM1ShrubOS |

## Package output

Ship `FM-1CeptionBridge.fwsc` beside releases; users point **Attached FM-1 → Bridge package**.

## Still TODO on-device

Vault at `0x093000`, full Ception opcodes, Big Screen export, cold-boot restore policy.