# EXP1 Storage stack (2026-11-30)

Replaces host-only **ELW1** full-grid dump with the original **EXP1** page-store used by Exploration Lite 1.3.3 / Kiloblocks 2.0.

## New files
| File | Role |
|------|------|
| `include/LZ4.h` `src/LZ4.cpp` | Block LZ4 compress/uncompress (binary `LZ4_compress` / `LZ4_uncompress`) |
| `include/StorageFile.h` `src/StorageFile.cpp` | EXP1 page file + B-tree object index + journal |

## On-disk layout
- **File** `save%02d.dat`
  - Page size **0x400** (matches `PageCache::Init(..., 0x400, ...)`)
  - Page 0 header: `magic=EXP1(0x31505845) pageSize pageCount freelist root headerBytes headerObjSize`
  - Objects keyed by `EncodeWorldPos(wx,wz)` = `((floor_div16(z)+0x8000)<<16) \| (floor_div16(x)+0x8000)` (**Z high, X low** — fixed vs earlier wrong order)
- **Journal** `save%02d.dat-journal` applied on Open
- **Header object**: 6×int `{originX,Y,Z, sizeX,Y,Z}`
- **Chunk object**: 16-byte header `{worldX, worldZ, flags, lz4Size}` + LZ4 payload  
  Payload size = `ry*0x3000+0x210` (`ry=ceil(sizeY/16)`): types `ry*0x1000` + states `ry*0x2000` + sun/aux `0x210`

## API (`GridData`)
- `OpenStorage` / `CloseStorage` / `SetStorage`
- `ChunkDataSize`, `EnsureChunkBuffers`
- `CopyRegionsToChunk` / `CopyChunkToRegions`
- `SaveChunk` / `LoadChunk` / `SaveColumn` / `LoadColumn`
- `SaveWorld` / `LoadWorld` — EXP1 primary; ELW1 still loadable as legacy

## Game
- `SaveWorld`/`LoadWorld` use `save%02d.dat`
- Game list probes `save%02d.dat` first, then `world_%d.elw`

## Selftest
Host unit test (LZ4 round-trip + StorageFile create/write/reopen/read) **PASS**.

## Still TODO (next)
- True sliding window: do not keep full `cellTypes`/`cellStates` for huge worlds — stream columns via `ProcessChunk` / pending queue (binary deque of `ProcessChunkArgs`).
- Wire sunTop/sunUsed into the 0x210 tail.
- Incremental dirty-column save during play (not only full SaveWorld).
- PageCache as separate class if tighter binary parity needed (currently folded into StorageFile).
