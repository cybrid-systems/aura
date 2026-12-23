// tests/scaffolds/module_test_scaffold.cpp — TEMPLATE only.
//
// @category: integration
// @reason: TEMPLATE only — copy to tests/<src-aligned-subdir>/test_<module>_<feature>.cpp
//          and register via aura_add_domain_test() in CMakeLists.txt.
//
// This file is NOT a CMake target. Do not add_executable it.
//
// Policy: tests/HOMES.md (the one decision tree). tests/README.md is how to run suites.
//
// ── BEFORE YOU CREATE A NEW FILE ──────────────────────────────────────────
// 1. python3 tests/run.py home "<query>" — append to that file. STOP when it hits.
// 2. Schema-only? → obs_schema_cases.hpp row, STOP.
// 3. Same family already has a file? → extend it (add AC + run_all), STOP.
// 4. Only then copy this template to tests/<src-module>/test_<module>_<feature>.cpp
// 5. NEVER a new issue-numbered name (test_issue_*, *_<digits>.py/.aura/.cpp,
//    check_*_<digits>.py). python3 build.py gate rejects the add.
//
// ── COPY-PASTE CHECKLIST ──────────────────────────────────────────────────
//  [ ] Name: tests/<src-module>/test_<module>_<feature>.cpp  (NO issue suffix)
//  [ ] Banner: // Issue #NNNN — …   (number in comment only)
//  [ ] CMakeLists.txt:
//        aura_add_domain_test(test_<module>_<feature>)
//        aura_domain_test_link_light(test_<module>_<feature>)   # default
//        add_dependencies(all_domain_test_targets test_<module>_<feature>)
//  [ ] Coverage: scripts/coverage/manifests/<N>.json if declarative AC
//  [ ] ninja -C build test_<module>_<feature> && ./build/test_<module>_<feature>
