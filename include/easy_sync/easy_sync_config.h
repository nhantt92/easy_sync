#ifndef EASY_SYNC_CONFIG_H
#define EASY_SYNC_CONFIG_H
/* Library version (semver), independent of the wire version in wire.h. */
#define EASY_SYNC_VERSION_MAJOR 0
#define EASY_SYNC_VERSION_MINOR 1
#define EASY_SYNC_VERSION_PATCH 0

/* Define on the compiler command line to leave a side out of the build:
 *   EASY_SYNC_DISABLE_NODE     node.c is not needed (gateway)
 *   EASY_SYNC_DISABLE_MASTER   master.c is not needed (firmware)
 * wire.c is always needed. */
#endif
