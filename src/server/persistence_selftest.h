#ifndef SERVER_PERSISTENCE_SELFTEST_H
#define SERVER_PERSISTENCE_SELFTEST_H

#include <stdbool.h>

// Checks the chunk encoding (src/persistence/chunk_serial.c) and the world save
// (src/persistence/world_save.c): round trips, rejection of malformed streams,
// region addressing at both signs, corrupted region and level files, and
// read-only mode. The save uses paths relative to the working directory, so the
// test creates a scratch directory, works inside it and removes it, and never
// touches the "world" next to the caller.
//
// Run by --test-persistence, before any server or thread exists. Logs one
// "PERSISTENCE_TEST: PASS" line, or a "PERSISTENCE_TEST: FAIL" line per failed
// check.
bool RunPersistenceSelfTest(void);

#endif
