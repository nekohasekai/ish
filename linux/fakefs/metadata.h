#ifndef ROOTS_FAKEFS_METADATA_H
#define ROOTS_FAKEFS_METADATA_H

#include <stdbool.h>
#include <stdint.h>
#include "fs/fake-db.h"

int metadata_open(const char *database, int root);

bool metadata_lookup(const char *path, struct ish_stat *stat, uint64_t *inode);
uint64_t metadata_create(const char *path, const struct ish_stat *stat);
void metadata_link(const char *path, uint64_t inode);
void metadata_unlink(const char *path, uint64_t inode);
void metadata_rename(const char *from, const char *to, uint64_t victim);
void metadata_setattr(uint64_t inode, const struct ish_stat *stat);

bool metadata_populated(const char *directory);
void metadata_flush(void);
int64_t metadata_version(void);

#endif
