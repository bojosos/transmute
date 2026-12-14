/* Additional Darwin synchronization commands used by SQLite's unix VFS. */
#ifndef ALCHEMY_SQLITE_FCNTL_H
#define ALCHEMY_SQLITE_FCNTL_H
#include_next <fcntl.h>
#include <sys/types.h>

#define F_FULLFSYNC 51
#define F_BARRIERFSYNC 85

#endif
