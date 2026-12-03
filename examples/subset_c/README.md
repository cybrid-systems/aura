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
