/*
 * The local copy of file data, on disk, that a cache keeps.
 */
#ifndef STORE_H
#define	STORE_H

#include "zso.h"

struct store;

void	store_init(const char *, uint64_t);
struct store *store_get(uint64_t, uint64_t, uint64_t);
void	store_rele(struct store *);
void	store_lock(struct store *);
void	store_unlock(struct store *);
bool	store_version(struct store *, struct zso_ver *, uint64_t *);
bool	store_set_version(struct store *, const struct zso_ver *, uint64_t);
bool	store_has(struct store *, uint64_t);
ssize_t	store_read(struct store *, uint64_t, void *);
ssize_t	store_peek(struct store *, uint64_t, size_t, void *, size_t);
void	store_write(struct store *, uint64_t, const void *, size_t);

#endif
