/*
 * zcachefs - a read cache for a directory on a remote zsod.
 *
 * Nothing is answered from the cache unless the origin guarantees at that
 * time that it is current: either there is a grant (see origin.c), or the
 * origin was asked.  When the origin can not be reached, the grants are good
 * until the session runs out, and then everything fails with EHOSTUNREACH.
 * With -s, old contents are given instead, and the extended attribute
 * user.zcache.state tells so.
 *
 * The kernel keeps no attributes and names for us, for it could not know when
 * to stop.  For the data, see pages_main().
 */
#define	FUSE_USE_VERSION	314

#include <sys/queue.h>

#include <err.h>
#include <errno.h>
#include <fuse_lowlevel.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "store.h"
#include "zso.h"

#define	NBUCKET		65536
#define	RPC_MS		10000
#define	DIAL_MS		3000
#define	RETRY_MS	1000	/* between attempts to reach the origin */
#define	POOLMAX		16
#define	ASK_MS		1000	/* how often a read asks for a grant */
#define	PAGE_MS		10	/* a page without a grant may be used */
#define	PAGE_BATCH	256
#define	LISTMAX		(1 << 24)	/* names in a directory */
#define	STATE_XATTR	"user.zcache.state"

struct handle {
	uint32_t	type;
	uint32_t	len;
	uint8_t		data[ZSO_HANDLEMAX];
};

struct node;

/* A name in a directory.  Without a node, the name does not exist. */
struct entry {
	char			*name;
	struct node		*node;
	SLIST_ENTRY(entry)	link;
};

struct item {
	char		*name;
	uint64_t	ino;
	uint8_t		type;
};

struct listing {
	struct item	*items;
	size_t		n;
	size_t		cap;
	uint64_t	grant;		/* all of it was read under this */
	int		refs;
};

struct node {
	struct handle		h;
	uint64_t		lookups;	/* that the kernel has */
	int			refs;
	struct stat		st;
	struct zso_ver		ver;
	uint64_t		grant;		/* 0: none */
	int64_t			asked;		/* when st was true last */
	char			*target;	/* of a symbolic link */
	SLIST_HEAD(, entry)	entries;
	uint64_t		entries_grant;	/* of this directory */
	struct listing		*list;
	struct store		*store;
	pthread_mutex_t		fetch;		/* one at a time */
	LIST_ENTRY(node)	hash;
	bool			paged;		/* is on the list "pagers" */
	int64_t			drop_at;	/* 0: when the grant ends */
	LIST_ENTRY(node)	pager;
};

struct inval {
	uint64_t		id;
	int64_t			when;
	STAILQ_ENTRY(inval)	link;
};

static SSL_CTX *ctx;
static const char *origin;
static bool stale_ok;
static struct fuse_session *se;

/* The lock for all state below, but not for what is on the network. */
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static LIST_HEAD(, node) table[NBUCKET];
static struct node *root;
static char session[ZSO_IDHEX];		/* "" if there is none */
static uint64_t session_no;		/* counts them */
static bool down;			/* the last attempt failed */
static int64_t valid_until;		/* of the grants */
static int64_t lease_ms;
static STAILQ_HEAD(, inval) invals = STAILQ_HEAD_INITIALIZER(invals);
static struct conn *pool[POOLMAX];
static int npool;
static LIST_HEAD(, node) pagers = LIST_HEAD_INITIALIZER(pagers);
static uint64_t n_hit, n_check, n_fetch, n_stale;

static void
lock(void)
{

	(void)pthread_mutex_lock(&mtx);
}

static void
unlock(void)
{

	(void)pthread_mutex_unlock(&mtx);
}

/*
 * Nodes.  An inode number of the kernel is the address of the node.
 */
static unsigned int
bucket(const struct handle *h)
{
	unsigned int v = 2166136261U;
	uint32_t i;

	for (i = 0; i < h->len; i++)
		v = (v ^ h->data[i]) * 16777619U;
	return v % NBUCKET;
}

static bool
handle_get(struct buf *b, struct handle *h)
{
	const void *p;
	size_t n;

	memset(h, 0, sizeof(*h));
	h->type = get_u32(b);
	if ((p = get_data(b, &n, sizeof(h->data))) == NULL)
		return false;
	h->len = (uint32_t)n;
	memcpy(h->data, p, n);
	return true;
}

static void
handle_put(struct buf *b, const struct handle *h)
{

	put_u32(b, h->type);
	put_data(b, h->data, h->len);
}

static struct node *
node_get(const struct handle *h)
{
	struct node *n;
	unsigned int i = bucket(h);

	LIST_FOREACH(n, &table[i], hash)
		if (memcmp(&n->h, h, sizeof(*h)) == 0)
			break;
	if (n == NULL) {
		n = xcalloc(1, sizeof(*n));
		n->h = *h;
		SLIST_INIT(&n->entries);
		(void)pthread_mutex_init(&n->fetch, NULL);
		LIST_INSERT_HEAD(&table[i], n, hash);
	}
	n->refs++;
	return n;
}

static void
listing_rele(struct listing *l)
{
	size_t i;

	if (l == NULL || --l->refs != 0)
		return;
	for (i = 0; i < l->n; i++)
		free(l->items[i].name);
	free(l->items);
	free(l);
}

static void	node_rele(struct node *);

static void
entries_clear(struct node *n)
{
	struct entry *e;

	while ((e = SLIST_FIRST(&n->entries)) != NULL) {
		SLIST_REMOVE_HEAD(&n->entries, link);
		if (e->node != NULL)
			node_rele(e->node);
		free(e->name);
		free(e);
	}
	n->entries_grant = 0;
}

static void
node_rele(struct node *n)
{

	if (--n->refs != 0)
		return;
	LIST_REMOVE(n, hash);
	entries_clear(n);
	listing_rele(n->list);
	if (n->store != NULL)
		store_rele(n->store);
	(void)pthread_mutex_destroy(&n->fetch);
	free(n->target);
	free(n);
}

static struct node *
node_of(fuse_ino_t ino)
{

	return ino == FUSE_ROOT_ID ? root : (struct node *)(uintptr_t)ino;
}

static bool
session_valid(void)
{

	return now_ms() < valid_until;
}

static bool
granted(const struct node *n)
{

#ifdef ZSO_TEST_HOOKS
	const char *hook = getenv("ZSO_BREAK");

	if (hook != NULL && strcmp(hook, "expiry") == 0)
		return n->grant != 0;
#endif
	return n->grant != 0 && session_valid();
}

/*
 * The grants of the last session are void.  The origin may have ended it, and
 * then it did not tell us about changes.
 */
static void
grants_drop(void)
{
	struct inval *iv;
	struct node *n;
	int i;

	valid_until = 0;
	for (i = 0; i < NBUCKET; i++)
		LIST_FOREACH(n, &table[i], hash)
			n->grant = 0;
	while ((iv = STAILQ_FIRST(&invals)) != NULL) {
		STAILQ_REMOVE_HEAD(&invals, link);
		free(iv);
	}
}

/*
 * A notice can overtake the answer that has the grant.  So the ids of recent
 * notices are kept for longer than an answer can take.
 */
static bool
grant_was_broken(uint64_t id)
{
	const struct inval *iv;

	STAILQ_FOREACH(iv, &invals, link)
		if (iv->id == id)
			return true;
	return false;
}

static void
invals_trim(void)
{
	struct inval *iv;
	int64_t old = now_ms() - 3 * RPC_MS;

	while ((iv = STAILQ_FIRST(&invals)) != NULL && iv->when < old) {
		STAILQ_REMOVE_HEAD(&invals, link);
		free(iv);
	}
}

/*
 * Connections.
 */
static struct conn *
conn_join(const char *id, uint64_t *no)
{
	struct conn *c;
	struct buf in, out;
	int error;

	if ((c = conn_dial(ctx, origin, DIAL_MS)) == NULL)
		return NULL;
	conn_timeout(c, RPC_MS);
	buf_init(&in);
	buf_init(&out);
	put_str(&in, id);
	error = conn_call(c, OP_HELLO, &in, &out);
	buf_free(&in);
	buf_free(&out);
	if (error != 0) {
		conn_free(c);
		return NULL;
	}
	lock();
	if (strcmp(session, id) == 0)
		*no = session_no;
	else {
		conn_free(c);
		c = NULL;
	}
	unlock();
	return c;
}

static struct conn *
conn_get(uint64_t *no)
{
	struct conn *c = NULL;
	char id[ZSO_IDHEX];
	int i;

	lock();
	/* The origin may just have been restarted, so give it a moment. */
	for (i = 0; i < 2 * DIAL_MS / 50 && session[0] == '\0' && !down;
	    i++) {
		unlock();
		(void)usleep(50000);
		lock();
	}
	*no = session_no;
	if (npool > 0)
		c = pool[--npool];
	(void)strcpy(id, session);
	unlock();
	if (c != NULL || id[0] == '\0')
		return c;
	return conn_join(id, no);
}

static void
conn_put(struct conn *c, uint64_t no)
{

	lock();
	if (no == session_no && npool < POOLMAX) {
		pool[npool++] = c;
		c = NULL;
	}
	unlock();
	conn_free(c);
}

/*
 * Ask the origin.  All operations only read, so they can be repeated, for
 * example if a connection of the pool turns out to be dead.  Returns an
 * errno; EHOSTUNREACH if there is no answer.  *no is the session that the
 * grants in the answer belong to.
 */
static int
rpc(enum zso_op op, const struct buf *in, struct buf *out, uint64_t *no)
{
	struct conn *c;
	int try, error;

	for (try = 0; try < POOLMAX + 1; try++) {
		if ((c = conn_get(no)) == NULL)
			return EHOSTUNREACH;
		if ((error = conn_call(c, op, in, out)) != -1) {
			conn_put(c, *no);
			return error;
		}
		conn_free(c);
	}
	return EHOSTUNREACH;
}

/*
 * The session.
 */
static void
session_drop(uint64_t no)
{

	lock();
	if (no == session_no && session[0] != '\0') {
		/*
		 * The grants stay until valid_until.  The origin waits that
		 * long for us before it lets anybody change something.
		 */
		session[0] = '\0';
		while (npool > 0)
			conn_free(pool[--npool]);
	}
	unlock();
}

static void
kernel_forget(struct node *n)
{

	(void)fuse_lowlevel_notify_inval_inode(se,
	    n == root ? FUSE_ROOT_ID : (fuse_ino_t)(uintptr_t)n, 0, 0);
}

static struct node *
inval_apply(uint64_t id)
{
	struct inval *iv = xcalloc(1, sizeof(*iv));
	struct node *n;
	int i;

	iv->id = id;
	iv->when = now_ms();
	STAILQ_INSERT_TAIL(&invals, iv, link);
	for (i = 0; i < NBUCKET; i++)
		LIST_FOREACH(n, &table[i], hash)
			if (n->grant == id) {
				n->grant = 0;
				n->refs++;
				return n;
			}
	return NULL;
}

static bool
invals_receive(struct buf *msg, uint64_t no)
{
	struct node *n;
	uint64_t id;

	while (msg->pos < msg->len) {
		id = get_u64(msg);
		(void)get_u64(msg);
		(void)get_u64(msg);
		if (msg->err)
			return false;
		lock();
		if (no != session_no) {
			unlock();
			return false;
		}
		n = inval_apply(id);
		unlock();
		if (n != NULL) {
			kernel_forget(n);
			lock();
			node_rele(n);
			unlock();
		}
	}
	return true;
}

/* Take the notices of changes, until the connection breaks. */
static void
events_run(struct conn *c, uint64_t no)
{
	struct buf msg, none;
	uint32_t word;

	buf_init(&msg);
	buf_init(&none);
	while (conn_recv(c, &word, &msg) == 0 && word == OP_INVAL &&
	    invals_receive(&msg, no)) {
		lock();
		invals_trim();
		unlock();
#ifdef ZSO_TEST_HOOKS
		if (getenv("ZSO_SLOWACK") != NULL)
			(void)usleep(3000000);
#endif
		if (conn_send(c, OP_INVAL, &none) != 0)
			break;
	}
	buf_free(&msg);
	buf_free(&none);
}

/*
 * A read() comes to us each time.  But splice(), which cat uses, and private
 * mappings go through the pages of the kernel, and it asks for a page only
 * once.  With a grant, that is right until the grant ends.  Without one, the
 * page is good for the read that it was made for, so it goes away at once.
 */
static void
pages_note(struct node *n)
{

	lock();
	if (!n->paged) {
		n->paged = true;
		n->refs++;
		LIST_INSERT_HEAD(&pagers, n, pager);
	}
	n->drop_at = granted(n) ? 0 : now_ms() + PAGE_MS;
	unlock();
}

/* Called with the lock. */
static void
pages_unlist(struct node *n)
{

	n->paged = false;
	LIST_REMOVE(n, pager);
}

static void *
pages_main(void *arg)
{
	struct node *n, *next, *drop[PAGE_BATCH];
	int i, count = 0;

	(void)arg;
	for (;;) {
		if (count < PAGE_BATCH)
			(void)usleep(PAGE_MS * 1000);
		count = 0;
		lock();
		for (n = LIST_FIRST(&pagers); n != NULL &&
		    count < PAGE_BATCH; n = next) {
			next = LIST_NEXT(n, pager);
			if (granted(n) || n->drop_at > now_ms())
				continue;
			pages_unlist(n);
			drop[count++] = n;
		}
		unlock();
		for (i = 0; i < count; i++)
			kernel_forget(drop[i]);
		lock();
		for (i = 0; i < count; i++)
			node_rele(drop[i]);
		unlock();
	}
	return NULL;
}

struct events_arg {
	struct conn	*c;
	uint64_t	no;
};

static void *
events_main(void *arg)
{
	struct events_arg *ea = arg;

	events_run(ea->c, ea->no);
	conn_free(ea->c);
	session_drop(ea->no);
	free(ea);
	return NULL;
}

static bool
events_start(const char *id)
{
	struct events_arg *ea = xcalloc(1, sizeof(*ea));
	struct buf in, out;
	pthread_t t;

	buf_init(&in);
	buf_init(&out);
	if ((ea->c = conn_join(id, &ea->no)) == NULL ||
	    conn_call(ea->c, OP_EVENTS, &in, &out) != 0)
		goto fail;
	/* The origin sends something at least each lease / 3 + 1 s. */
	conn_timeout(ea->c, (int)lease_ms);
	if (pthread_create(&t, NULL, events_main, ea) != 0)
		goto fail;
	(void)pthread_detach(t);
	buf_free(&in);
	buf_free(&out);
	return true;
fail:
	conn_free(ea->c);
	free(ea);
	buf_free(&in);
	buf_free(&out);
	return false;
}

/* Returns the connection that renews the session. */
static struct conn *
session_start(uint64_t *no)
{
	struct buf in, out;
	struct handle h;
	struct conn *c;
	char id[ZSO_IDHEX];
	int64_t t0, ms = 0;
	int error;

	if ((c = conn_dial(ctx, origin, DIAL_MS)) == NULL)
		return NULL;
	conn_timeout(c, DIAL_MS);
	buf_init(&in);
	buf_init(&out);
	put_u32(&in, ZSO_PROTO);
	t0 = now_ms();
	error = conn_call(c, OP_SESSION, &in, &out);
	if (error == 0) {
		(void)get_str(&out, id, sizeof(id));
		ms = (int64_t)get_u64(&out);
		(void)handle_get(&out, &h);
		if (!get_done(&out) || !id_ok(id) || ms <= 0 || ms > 3600000)
			error = EPROTO;
	}
	buf_free(&in);
	buf_free(&out);
	if (error != 0) {
		conn_free(c);
		return NULL;
	}
	lock();
	if (root != NULL && memcmp(&root->h, &h, sizeof(h)) != 0) {
		unlock();
		warnx("the origin serves another directory now");
		conn_free(c);
		return NULL;
	}
	grants_drop();
	(void)strcpy(session, id);
	*no = ++session_no;
	lease_ms = ms;
	/* From before the request: the origin counts from later. */
	valid_until = t0 + ms;
	if (root == NULL)
		root = node_get(&h);
	unlock();
	if (!events_start(id)) {
		session_drop(*no);
		conn_free(c);
		return NULL;
	}
	return c;
}

/* Renew the session until it is gone. */
static void
session_keep(struct conn *c, uint64_t no)
{
	struct buf in, out;
	int64_t t0;
	int error, i;

	buf_init(&in);
	buf_init(&out);
	for (;;) {
		for (i = 0; i < lease_ms / 300; i++) {
			(void)usleep(100000);
			lock();
			error = session[0] == '\0' ? ESTALE : 0;
			unlock();
			if (error != 0)
				goto out;
		}
		t0 = now_ms();
		if ((error = conn_call(c, OP_RENEW, &in, &out)) != 0)
			goto out;
		lock();
		if (no == session_no && session[0] != '\0')
			valid_until = t0 + lease_ms;
		unlock();
	}
out:
	session_drop(no);
	buf_free(&in);
	buf_free(&out);
}

static struct events_arg first;

static void *
session_main(void *arg)
{
	struct conn *c = first.c;
	uint64_t no = first.no;

	(void)arg;
	for (;;) {
		lock();
		down = c == NULL;
		unlock();
		if (c != NULL) {
			session_keep(c, no);
			conn_free(c);
		}
		(void)usleep(RETRY_MS * 1000);
		c = session_start(&no);
	}
	return NULL;
}

/*
 * What the origin says about an object: attributes, version, grant.
 */
struct about {
	struct stat	st;
	struct zso_ver	ver;
	uint64_t	grant;
};

static bool
about_get(struct buf *b, struct about *a)
{

	get_attr(b, &a->st);
	get_ver(b, &a->ver);
	a->grant = get_u64(b);
	return !b->err;
}

static void
about_apply(struct node *n, const struct about *a, uint64_t no)
{

	n->st = a->st;
	n->ver = a->ver;
	n->asked = now_ms();
	n->grant = 0;
	if (a->grant != 0 && no == session_no && !grant_was_broken(a->grant))
		n->grant = a->grant;
}

static bool
unreachable(int error)
{

	return error == EHOSTUNREACH;
}

/*
 * Make n->st current, and take a grant if there is one to have.  Returns 0
 * with *st set, or an errno.  In stale mode, an old answer is good enough
 * when the origin is away.
 */
static int
node_refresh(struct node *n, struct stat *st)
{
	struct buf in, out;
	struct about a;
	uint64_t no;
	int error;

	lock();
	if (granted(n)) {
		*st = n->st;
		n_hit++;
		unlock();
		return 0;
	}
	unlock();
	buf_init(&in);
	buf_init(&out);
	handle_put(&in, &n->h);
	error = rpc(OP_GETATTR, &in, &out, &no);
	if (error == 0 && (!about_get(&out, &a) || !get_done(&out)))
		error = EPROTO;
	lock();
	if (error == 0) {
		about_apply(n, &a, no);
		*st = n->st;
		n_check++;
	} else if (unreachable(error) && stale_ok && n->asked != 0) {
		*st = n->st;
		n_stale++;
		error = 0;
	}
	unlock();
	buf_free(&in);
	buf_free(&out);
	return error;
}

/*
 * Names.  Called with the lock.  The names of a directory are kept with the
 * grant that they were read under, and are good as long as it is.
 */
static struct entry *
entry_find(struct node *dir, const char *name)
{
	struct entry *e;

	SLIST_FOREACH(e, &dir->entries, link)
		if (strcmp(e->name, name) == 0)
			return e;
	return NULL;
}

static void
entry_add(struct node *dir, const char *name, struct node *n, uint64_t grant)
{
	struct entry *e;

	if (grant == 0 || !granted(dir) || dir->grant != grant)
		return;
	if (dir->entries_grant != grant) {
		entries_clear(dir);
		dir->entries_grant = grant;
	}
	if (entry_find(dir, name) != NULL)
		return;
	e = xcalloc(1, sizeof(*e));
	e->name = xstrdup(name);
	if ((e->node = n) != NULL)
		n->refs++;
	SLIST_INSERT_HEAD(&dir->entries, e, link);
}

/* Returns a node with a reference in *np, NULL if the name is not there. */
static int
lookup_remote(struct node *dir, const char *name, struct node **np)
{
	char target[PATH_MAX + 1];
	struct buf in, out;
	struct handle h;
	struct about a;
	struct node *n = NULL;
	uint64_t no, grant;
	bool there;
	int error;

	buf_init(&in);
	buf_init(&out);
	handle_put(&in, &dir->h);
	put_str(&in, name);
	if ((error = rpc(OP_LOOKUP, &in, &out, &no)) != 0)
		goto done;
	if ((there = get_u8(&out) != 0)) {
		if (!handle_get(&out, &h) ||
		    !get_str(&out, target, sizeof(target)) ||
		    !about_get(&out, &a))
			error = EPROTO;
	}
	grant = get_u64(&out);
	if (!get_done(&out))
		error = EPROTO;
	if (error != 0)
		goto done;
	lock();
	if (there) {
		n = node_get(&h);
		about_apply(n, &a, no);
		if (n->target == NULL && S_ISLNK(a.st.st_mode))
			n->target = xstrdup(target);
	}
	if (no == session_no)
		entry_add(dir, name, n, grant);
	unlock();
done:
	buf_free(&in);
	buf_free(&out);
	*np = n;
	return error;
}

static int
lookup(struct node *dir, const char *name, struct node **np, struct stat *st)
{
	struct entry *e;
	struct stat dst;
	bool found = false;
	int error;

	/* Get a grant for the directory first, so that the name stays. */
	if ((error = node_refresh(dir, &dst)) != 0)
		return error;
	lock();
	if (granted(dir) && dir->entries_grant == dir->grant &&
	    (e = entry_find(dir, name)) != NULL) {
		found = true;
		if ((*np = e->node) != NULL)
			(*np)->refs++;
	}
	unlock();
	if (!found) {
		error = lookup_remote(dir, name, np);
		if (error == 0 && *np != NULL) {
			lock();
			*st = (*np)->st;
			unlock();
			return 0;
		}
		if (unreachable(error) && stale_ok) {
			lock();
			if ((e = entry_find(dir, name)) != NULL) {
				error = 0;
				if ((*np = e->node) != NULL)
					(*np)->refs++;
			}
			unlock();
		}
	}
	if (error != 0)
		return error;
	if (*np == NULL)
		return ENOENT;
	if ((error = node_refresh(*np, st)) != 0) {
		lock();
		node_rele(*np);
		unlock();
	}
	return error;
}

/*
 * File data.
 */
static struct store *
node_store(struct node *n)
{
	struct store *s;

	lock();
	if (n->store == NULL && n->ver.object != 0)
		n->store = store_get(n->ver.ds_guid, n->ver.object,
		    n->ver.gen);
	s = n->store;
	unlock();
	return s;
}

/* The chunk from the store, if it has the version that we want. */
static ssize_t
read_local(struct store *s, const struct zso_ver *want, uint64_t chunk,
    void *p)
{
	struct zso_ver have;
	uint64_t size;
	ssize_t n = -1;

	store_lock(s);
	if (store_version(s, &have, &size) &&
	    (want == NULL || ver_same(&have, want))) {
		n = store_read(s, chunk, p);
		/* Remember if this version is on the disk of the origin. */
		if (n >= 0 && want != NULL)
			(void)store_set_version(s, want, size);
	}
	store_unlock(s);
	return n;
}

static void
keep_chunk(struct node *n, struct store *s, const struct zso_ver *v,
    uint64_t size, uint64_t chunk, const void *p, size_t len)
{
	bool ok;

	/*
	 * An answer can be late.  While there is a grant, only its version
	 * goes to the store.
	 */
	lock();
	ok = !granted(n) || n->ver.seq == v->seq;
	unlock();
	if (!ok || (v->flags & ZSO_VER_STABLE) == 0)
		return;
	store_lock(s);
	if (store_set_version(s, v, size))
		store_write(s, chunk, p, len);
	store_unlock(s);
}

/* Ask the origin for the chunk, or if the one we have is still right. */
static ssize_t
read_remote(struct node *n, struct store *s, uint64_t chunk, uint8_t *p)
{
	struct zso_ver have, v;
	struct buf in, out;
	const void *data;
	uint64_t size = 0, no;
	size_t len = 0;
	ssize_t got = -1;
	uint8_t how;
	bool has;
	int error;

	memset(&have, 0, sizeof(have));
	store_lock(s);
	got = store_read(s, chunk, p);
	has = got >= 0 && store_version(s, &have, &size);
	store_unlock(s);
	buf_init(&in);
	buf_init(&out);
	handle_put(&in, &n->h);
	put_u64(&in, chunk * ZSO_CHUNK);
	put_u32(&in, ZSO_CHUNK);
	put_u8(&in, has);
	put_ver(&in, &have);
	error = rpc(OP_READVER, &in, &out, &no);
	if (error != 0)
		goto done;
	how = get_u8(&out);
	get_ver(&out, &v);
	size = get_u64(&out);
	if (how == 0) {
		if (!has || !get_done(&out))
			error = EPROTO;
		else {
			/* As in read_local(). */
			store_lock(s);
			if (store_version(s, &have, &size) &&
			    ver_same(&have, &v))
				(void)store_set_version(s, &v, size);
			store_unlock(s);
		}
		n_check++;
		goto done;
	}
	if ((data = get_data(&out, &len, ZSO_CHUNK)) == NULL ||
	    !get_done(&out) || size > INT64_MAX) {
		error = EPROTO;
		goto done;
	}
	memcpy(p, data, len);
	got = (ssize_t)len;
	n_fetch++;
	/* A short chunk that is not the last one can not be described. */
	if (how == 1 && (chunk * ZSO_CHUNK >= size ||
	    len == (size - chunk * ZSO_CHUNK < ZSO_CHUNK ?
	    size - chunk * ZSO_CHUNK : ZSO_CHUNK)))
		keep_chunk(n, s, &v, size, chunk, p, len);
done:
	buf_free(&in);
	buf_free(&out);
	return error != 0 ? -error : got;
}

static ssize_t
read_chunk(struct node *n, uint64_t chunk, uint8_t *p)
{
	struct store *s;
	struct zso_ver want;
	struct stat st;
	ssize_t got;
	bool ok;

	if ((s = node_store(n)) == NULL)
		return -EIO;
	/*
	 * The grant has to be good at some time during the call, so it is
	 * enough to look before the data is read.
	 */
	lock();
	ok = granted(n);
	want = n->ver;
	if (!ok && now_ms() - n->asked > ASK_MS) {
		/* A file that stays open gets its grant back here. */
		unlock();
		(void)node_refresh(n, &st);
		lock();
		ok = granted(n);
		want = n->ver;
	}
	unlock();
	if (ok && (got = read_local(s, &want, chunk, p)) >= 0) {
		lock();
		n_hit++;
		unlock();
		return got;
	}
	(void)pthread_mutex_lock(&n->fetch);
	/* Someone else may have fetched it while we waited. */
	lock();
	ok = granted(n);
	want = n->ver;
	unlock();
	if (!ok || (got = read_local(s, &want, chunk, p)) < 0)
		got = read_remote(n, s, chunk, p);
	(void)pthread_mutex_unlock(&n->fetch);
	if (got == -EHOSTUNREACH && stale_ok) {
		got = read_local(s, NULL, chunk, p);
		lock();
		n_stale++;
		unlock();
		if (got < 0)
			got = -EHOSTUNREACH;
	}
	return got;
}

/* A part of a chunk from memory.  This is what read_chunk() does first. */
static ssize_t
read_memory(struct node *n, uint64_t chunk, size_t skip, void *p, size_t len)
{
	struct zso_ver want, have;
	struct store *s;
	uint64_t size;
	ssize_t got = -1;
	bool ok;

	if ((s = node_store(n)) == NULL)
		return -1;
	lock();
	ok = granted(n);
	want = n->ver;
	unlock();
	if (!ok)
		return -1;
	store_lock(s);
	if (store_version(s, &have, &size) && ver_same(&have, &want))
		got = store_peek(s, chunk, skip, p, len);
	store_unlock(s);
	return got;
}

/*
 * FUSE operations.
 */
static void
fs_init(void *arg, struct fuse_conn_info *ci)
{

	(void)arg;
	(void)ci;
}

static void
fs_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct fuse_entry_param e;
	struct node *n = NULL;
	int error;

	memset(&e, 0, sizeof(e));
	if (strlen(name) > ZSO_NAMEMAX) {
		(void)fuse_reply_err(req, ENAMETOOLONG);
		return;
	}
	error = lookup(node_of(parent), name, &n, &e.attr);
	if (error != 0) {
		(void)fuse_reply_err(req, error);
		return;
	}
	lock();
	n->lookups++;		/* takes over the reference if first */
	if (n->lookups > 1)
		node_rele(n);
	unlock();
	e.ino = n == root ? FUSE_ROOT_ID : (fuse_ino_t)(uintptr_t)n;
	e.generation = 1;
	if (fuse_reply_entry(req, &e) != 0) {
		lock();
		if (--n->lookups == 0)
			node_rele(n);
		unlock();
	}
}

static void
fs_forget(fuse_req_t req, fuse_ino_t ino, uint64_t count)
{
	struct node *n = node_of(ino);

	if (n != root) {
		lock();
		n->lookups -= count < n->lookups ? count : n->lookups;
		if (n->lookups == 0 && n->paged) {
			pages_unlist(n);
			node_rele(n);
		}
		if (n->lookups == 0)
			node_rele(n);
		unlock();
	}
	fuse_reply_none(req);
}

static void
fs_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct stat st;
	int error;

	(void)fi;
	if ((error = node_refresh(node_of(ino), &st)) != 0)
		(void)fuse_reply_err(req, error);
	else
		(void)fuse_reply_attr(req, &st, 0);
}

static void
fs_readlink(fuse_req_t req, fuse_ino_t ino)
{
	const struct node *n = node_of(ino);

	/* The target of a symbolic link can not be changed. */
	if (n->target == NULL)
		(void)fuse_reply_err(req, EINVAL);
	else
		(void)fuse_reply_readlink(req, n->target);
}

static void
fs_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct stat st;
	int error;

	if ((fi->flags & O_ACCMODE) != O_RDONLY) {
		(void)fuse_reply_err(req, EROFS);
		return;
	}
	if ((error = node_refresh(node_of(ino), &st)) != 0) {
		(void)fuse_reply_err(req, error);
		return;
	}
	fi->direct_io = 1;
	(void)fuse_reply_open(req, fi);
}

static void
fs_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	struct node *n = node_of(ino);
	uint8_t *chunk = xmalloc(ZSO_CHUNK), *out = xmalloc(size);
	size_t done = 0, skip, len;
	uint64_t no;
	ssize_t got = 0;

	(void)fi;
	while (done < size) {
		no = (uint64_t)(off + (off_t)done) / ZSO_CHUNK;
		skip = (uint64_t)(off + (off_t)done) % ZSO_CHUNK;
		len = size - done < ZSO_CHUNK - skip ? size - done :
		    ZSO_CHUNK - skip;
		if ((got = read_memory(n, no, skip, out + done, len)) >= 0) {
			done += (size_t)got;
			if ((size_t)got < len)
				break;
			continue;
		}
		got = read_chunk(n, no, chunk);
		if (got < 0 || (size_t)got <= skip)
			break;
		len = (size_t)got - skip;
		if (len > size - done)
			len = size - done;
		memcpy(out + done, chunk + skip, len);
		done += len;
		if (got < ZSO_CHUNK)
			break;
	}
	pages_note(n);
	if (got < 0 && done == 0)
		(void)fuse_reply_err(req, (int)-got);
	else
		(void)fuse_reply_buf(req, (char *)out, done);
	free(chunk);
	free(out);
}

static void
listing_add(struct listing *l, const char *name, uint64_t ino, uint8_t type)
{

	if (l->n == l->cap) {
		l->cap = l->cap != 0 ? l->cap * 2 : 64;
		l->items = realloc(l->items, l->cap * sizeof(*l->items));
		if (l->items == NULL)
			err(1, "realloc");
	}
	l->items[l->n].name = xstrdup(name);
	l->items[l->n].ino = ino;
	l->items[l->n++].type = type;
}

static int
listing_part(struct node *n, struct listing *l, uint64_t *pos, bool *eof)
{
	char name[ZSO_NAMEMAX + 1];
	struct buf in, out;
	uint64_t ino, no, grant, before = *pos;
	size_t n0 = l->n;
	int error;

	buf_init(&in);
	buf_init(&out);
	handle_put(&in, &n->h);
	put_u64(&in, *pos);
	if ((error = rpc(OP_LIST, &in, &out, &no)) != 0)
		goto done;
	while (get_u8(&out) == 1) {
		if (!get_str(&out, name, sizeof(name)) || !name_ok(name))
			break;
		ino = get_u64(&out);
		listing_add(l, name, ino, get_u8(&out));
	}
	*eof = get_u8(&out) != 0;
	*pos = get_u64(&out);
	grant = get_u64(&out);
	if (!get_done(&out) || l->n > LISTMAX ||
	    (!*eof && (l->n == n0 || *pos == before)))
		error = EPROTO;
	lock();
	if (no != session_no || grant != l->grant)
		l->grant = 0;
	unlock();
done:
	buf_free(&in);
	buf_free(&out);
	return error;
}

static int
listing_get(struct node *n, struct listing **lp)
{
	struct listing *l;
	struct stat st;
	uint64_t pos = 0;
	bool eof = false;
	int error;

	if ((error = node_refresh(n, &st)) != 0)
		return error;
	if (!S_ISDIR(st.st_mode))
		return ENOTDIR;
	l = xcalloc(1, sizeof(*l));
	l->refs = 1;
	lock();
	if (n->list != NULL && granted(n) && n->list->grant == n->grant) {
		free(l);
		*lp = n->list;
		(*lp)->refs++;
		unlock();
		return 0;
	}
	l->grant = granted(n) ? n->grant : 0;
	unlock();
	while (error == 0 && !eof)
		error = listing_part(n, l, &pos, &eof);
	lock();
	if (error == 0 && (stale_ok ||
	    (l->grant != 0 && granted(n) && l->grant == n->grant))) {
		listing_rele(n->list);
		n->list = l;
		l->refs++;
	} else if (unreachable(error) && stale_ok && n->list != NULL) {
		listing_rele(l);
		l = n->list;
		l->refs++;
		n_stale++;
		error = 0;
	}
	if (error != 0)
		listing_rele(l);
	unlock();
	*lp = l;
	return error;
}

static void
fs_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct listing *l;
	int error;

	if ((error = listing_get(node_of(ino), &l)) != 0) {
		(void)fuse_reply_err(req, error);
		return;
	}
	fi->fh = (uint64_t)(uintptr_t)l;
	(void)fuse_reply_open(req, fi);
}

static void
fs_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{

	(void)ino;
	lock();
	listing_rele((struct listing *)(uintptr_t)fi->fh);
	unlock();
	(void)fuse_reply_err(req, 0);
}

static void
fs_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	const struct listing *l = (const void *)(uintptr_t)fi->fh;
	const struct node *dir = node_of(ino);
	char *out = xmalloc(size);
	size_t used = 0, n, i;
	const char *name;
	struct stat st;

	memset(&st, 0, sizeof(st));
	for (i = (size_t)off; i < l->n + 2; i++) {
		if (i < 2) {		/* the parent is not known here */
			name = i == 0 ? "." : "..";
			st.st_ino = i == 0 ? dir->st.st_ino : (ino_t)-1;
			st.st_mode = S_IFDIR;
		} else {
			name = l->items[i - 2].name;
			st.st_ino = l->items[i - 2].ino;
			st.st_mode = (mode_t)l->items[i - 2].type << 12;
		}
		n = fuse_add_direntry(req, out + used, size - used,
		    name, &st, (off_t)i + 1);
		if (n > size - used)
			break;
		used += n;
	}
	(void)fuse_reply_buf(req, out, used);
	free(out);
}

static void
fs_statfs(fuse_req_t req, fuse_ino_t ino)
{
	struct statvfs sv;
	struct buf in, out;
	uint64_t no;
	int error;

	(void)ino;
	memset(&sv, 0, sizeof(sv));
	buf_init(&in);
	buf_init(&out);
	if ((error = rpc(OP_STATFS, &in, &out, &no)) == 0) {
		sv.f_bsize = sv.f_frsize = get_u64(&out);
		sv.f_blocks = get_u64(&out);
		sv.f_bfree = get_u64(&out);
		sv.f_bavail = get_u64(&out);
		sv.f_files = get_u64(&out);
		sv.f_ffree = get_u64(&out);
		sv.f_favail = sv.f_ffree;
		sv.f_namemax = ZSO_NAMEMAX;
		if (!get_done(&out))
			error = EPROTO;
	}
	buf_free(&in);
	buf_free(&out);
	if (error != 0)
		(void)fuse_reply_err(req, error);
	else
		(void)fuse_reply_statfs(req, &sv);
}

/*
 * "current", or "stale" with the seconds since the origin confirmed the
 * object.  The counters are for the tests and for the curious.
 */
static void
state_string(struct node *n, char *s, size_t size)
{
	struct stat st;
	bool current;

	current = node_refresh(n, &st) == 0;
	lock();
	if (current && (granted(n) || n->asked > now_ms() - 1000))
		(void)snprintf(s, size, "current grant=%d hit=%llu check=%llu "
		    "fetch=%llu stale=%llu", granted(n),
		    (unsigned long long)n_hit, (unsigned long long)n_check,
		    (unsigned long long)n_fetch, (unsigned long long)n_stale);
	else
		(void)snprintf(s, size, "stale %lld",
		    (long long)(now_ms() - n->asked) / 1000);
	unlock();
}

static void
fs_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name, size_t size)
{
	char s[256];

	if (strcmp(name, STATE_XATTR) != 0) {
		(void)fuse_reply_err(req, ENODATA);
		return;
	}
	state_string(node_of(ino), s, sizeof(s));
	if (size == 0)
		(void)fuse_reply_xattr(req, strlen(s));
	else if (size < strlen(s))
		(void)fuse_reply_err(req, ERANGE);
	else
		(void)fuse_reply_buf(req, s, strlen(s));
}

static const struct fuse_lowlevel_ops ops = {
	.init		= fs_init,
	.lookup		= fs_lookup,
	.forget		= fs_forget,
	.getattr	= fs_getattr,
	.readlink	= fs_readlink,
	.open		= fs_open,
	.read		= fs_read,
	.opendir	= fs_opendir,
	.readdir	= fs_readdir,
	.releasedir	= fs_releasedir,
	.statfs		= fs_statfs,
	.getxattr	= fs_getxattr,
};

static void
usage(void)
{

	(void)fprintf(stderr, "usage: zcachefs [-s] -k keyfile -c cachedir "
	    "[-m max-MiB] host[:port] mountpoint\n");
	exit(2);
}

static void
mount_and_loop(const char *mnt)
{
	char name[] = "zcachefs", o[] = "-o",
	    options[] = "ro,default_permissions,allow_other,"
	    "fsname=zcachefs,subtype=zcachefs";
	char *argv[] = { name, o, options, NULL };
	struct fuse_args args = FUSE_ARGS_INIT(3, argv);
	struct fuse_loop_config *cfg;
	pthread_t t;

	se = fuse_session_new(&args, &ops, sizeof(ops), NULL);
	if (se == NULL || fuse_set_signal_handlers(se) != 0)
		errx(1, "fuse");
	/* The root has to be known before the kernel asks. */
	if ((first.c = session_start(&first.no)) == NULL)
		errx(1, "%s: no answer from the origin", origin);
	if (fuse_session_mount(se, mnt) != 0)
		errx(1, "%s: can not mount", mnt);
	if (pthread_create(&t, NULL, session_main, NULL) != 0 ||
	    pthread_create(&t, NULL, pages_main, NULL) != 0)
		errx(1, "pthread_create");
	(void)printf("zcachefs: ready\n");
	(void)fflush(stdout);
	cfg = fuse_loop_cfg_create();
	(void)fuse_session_loop_mt(se, cfg);
	fuse_loop_cfg_destroy(cfg);
	fuse_session_unmount(se);
	/* The other threads still use the state. */
	_exit(0);
}

int
main(int argc, char **argv)
{
	const char *key = NULL, *dir = NULL;
	uint64_t max = 10240;
	int ch;

	while ((ch = getopt(argc, argv, "c:k:m:s")) != -1) {
		switch (ch) {
		case 'c':
			dir = optarg;
			break;
		case 'k':
			key = optarg;
			break;
		case 'm':
			max = strtoull(optarg, NULL, 10);
			break;
		case 's':
			stale_ok = true;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 2 || key == NULL || dir == NULL || max == 0 ||
	    max > UINT64_MAX >> 20)
		usage();
	origin = argv[0];
	ctx = tls_init(key, false);
	store_init(dir, max << 20);
	mount_and_loop(argv[1]);
	return 0;
}
