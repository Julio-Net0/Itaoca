#ifndef SERVER_PERSISTENCE_FAULT_SELFTEST_H
#define SERVER_PERSISTENCE_FAULT_SELFTEST_H

#include "server/server.h"

#include <stdbool.h>

// Checks that a save which cannot be read or written never costs the player
// what is already on disk or still in memory. Each works in a scratch directory
// of its own, removes it, and logs one "PERSISTENCE_FAULT_TEST: PASS" line, or a
// "PERSISTENCE_FAULT_TEST: FAIL" line per failed check. Run by
// --test-persistence.

// The files alone: unopenable regions, and a missing, damaged, unopenable or
// unwritable level.bin. Before any server or thread exists.
bool RunPersistenceFaultFileTest(void);

// A running world: evictions whose save fails, and chunks whose saved copy
// cannot be read. Server must be settled and have been started read-only, so
// that it never opened the "world" next to the caller.
bool RunPersistenceFaultWorldTest(ServerState *Server);

#endif
