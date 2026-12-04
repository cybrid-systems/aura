# No-runtime C subset examples (#5583, #5630)

Each directory is a small library written in the subset described in
`docs/subset-c.md` and compiled with `aura --emit-c --no-runtime`. None of
them links `libaura_rt`. `tests/python/process/test_subset_c.py` builds and
checks all three.

| Directory | What it shows |
| --- | --- |
| `ringbuf/` | a hosted C library (`ringbuf.c`/`ringbuf.h`) used by a hand-written `main.c` |
| `checksum/` | the same kind of code built `-ffreestanding -nostdlib` for a kernel module or firmware |
| `pid/` | replacing a legacy C controller: record golden I/O, rewrite with contracts, replay, compare speed and size |
| `modules/` | two subset files (`track.aura` requires `geom.aura`) calling the board's C (`c-extern` from `hal.h`); `tests/python/process/test_subset_c_modules.py` links and compares them (#5770) |
| `mmio/` | a UART driver on memory-mapped registers (`mmio-read32`/`mmio-write8!`) with an rx callback the board's C keeps and calls; `tests/python/process/test_subset_c_mmio.py` runs it on a host array and on the interpreter's register model (#5770) |
