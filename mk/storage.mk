SQLITE_C_SRC := third_party/sqlite/sqlite3.c
SQLITE_CFLAGS := -O2 -DSQLITE_ENABLE_FTS5 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION
STORAGE_SRCS := $(sort $(wildcard src/storage/*.cpp))
