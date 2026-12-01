# tests/fuzz/ — unified fuzzing (Issue #1935)

See **[docs/fuzzing.md](../../docs/fuzzing.md)** for full documentation.

```bash
./build.py fuzz --list
./build.py fuzz --all --quick
python3 tests/fuzz/corpus_tools.py status
python3 tests/fuzz/drivers/fuzz_aot_three_way.py --quick
```

`fuzz_aot_three_way.py` (#5565) compares the interpreter, `--ir`, and AOT-C on random programs whose calls are native in `docs/generated/aot-c-coverage.json`. Nightly runs it. A diff is minimized and stored by category under `reproducers/aot-three-way/`.

| Path | Role |
|------|------|
| `run_all.py` | Orchestrator |
| `common.py` | Shared paths / FuzzResult |
| `drivers/` | Individual fuzzers |
| `corpus/` | Seed inputs (`.sexpr`) |
| `reproducers/` | Crash artifacts |
