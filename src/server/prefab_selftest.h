#ifndef SERVER_PREFAB_SELFTEST_H
#define SERVER_PREFAB_SELFTEST_H

#include <stdbool.h>

// Checks the prefab registry and the stamping (src/world/prefab.c): files that
// must be rejected, replacement in place, the orientation codes, and prefabs
// replaced and added while other threads stamp. The prefab files it registers
// are written to a scratch directory, removed at the end.
//
// Run by --test-prefab, before any server or thread exists: it fills the block
// and prefab registries itself. Logs one "PREFAB_TEST: PASS" line, or a
// "PREFAB_TEST: FAIL" line per failed check.
bool RunPrefabSelfTest(void);

#endif
