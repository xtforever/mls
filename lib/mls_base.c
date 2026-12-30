/* disable macros to override m_alloc, ... */
#define MLS_DEBUG_DISABLE
#include "mls_base.h"
#include "mls_internal.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Debug globals */
int trace_level = 0;
MLS_THREAD_LOCAL int mls_errno = 0;
MLS_THREAD_LOCAL const char *mls_errfunc = "";
MLS_THREAD_LOCAL const char *mls_errfile = "";
MLS_THREAD_LOCAL int mls_errline = 0;
int error_occurred = 0;
static int UAF_PROTECTION = 0;
struct ls_st ML = {0}; // global master handle list
#if MLS_THREAD_SAFE
pthread_rwlock_t ml_lock;
pthread_mutex_t cs_map_lock = PTHREAD_MUTEX_INITIALIZER;
static MLS_THREAD_LOCAL int freeing_handle = 0;
static pthread_once_t ml_lock_once = PTHREAD_ONCE_INIT;

/* ml_lock is a recursive reader/writer lock: read operations (lock_handle
   with write=0) run concurrently, writes are exclusive. mls re-enters itself
   (m_alloc -> m_len(FH), m_free -> mls(FH), ...), so each thread tracks its
   nesting depth and only the outermost acquisition touches the rwlock.
   A read->write upgrade is not supported (would deadlock); it is a
   programmer error and reported by ERR(). */
#define MLS_LOCK_MAX_DEPTH 16
static MLS_THREAD_LOCAL int ml_lock_outer_write = 0;
static MLS_THREAD_LOCAL int ml_lock_depth = 0;

static void ml_lock_do_init (void) { pthread_rwlock_init (&ml_lock, NULL); }
void ml_lock_init (void) { pthread_once (&ml_lock_once, ml_lock_do_init); }

void mls_master_lock (int write)
{
	ml_lock_init ();
	int depth = ml_lock_depth;
	if (depth >= MLS_LOCK_MAX_DEPTH)
		ERR ("master lock nesting too deep");
	if (depth == 0) {
		if (write)
			pthread_rwlock_wrlock (&ml_lock);
		else
			pthread_rwlock_rdlock (&ml_lock);
		ml_lock_outer_write = write;
	} else if (write && !ml_lock_outer_write) {
		ERR ("master lock read->write upgrade");
	}
	ml_lock_depth = depth + 1;
}
void mls_master_unlock (void)
{
	int depth = ml_lock_depth;
	if (depth <= 0)
		ERR ("master lock underflow");
	depth--;
	ml_lock_depth = depth;
	if (depth == 0) {
		ml_lock_outer_write = 0;
		pthread_rwlock_unlock (&ml_lock);
	}
}
#else
static int freeing_handle = 0;
#endif
int FH = 0;
void (*mls_on_free) (int) = 0;

/* prototypes */
static int get_free_hdl (void);

#ifdef MLS_DEBUG
/* Allocation counters. They are intentionally plain size_t updated through
   __atomic builtins: m_alloc/m_free may run concurrently and a debug build
   must not add a global lock to every array operation. */
static struct mls_stats_st mstats;

static void stats_peak (size_t *peak, size_t value)
{
	size_t old = __atomic_load_n (peak, __ATOMIC_RELAXED);

	while (value > old && !__atomic_compare_exchange_n (peak, &old, value,
							    0, __ATOMIC_RELAXED,
							    __ATOMIC_RELAXED)) {
	}
}

static void stats_alloc (size_t bytes, int owns)
{
	size_t live;

	__atomic_add_fetch (&mstats.alloc_count, 1, __ATOMIC_RELAXED);
	live = __atomic_add_fetch (&mstats.live_handles, 1, __ATOMIC_RELAXED);
	stats_peak (&mstats.peak_handles, live);
	if (owns && bytes) {
		__atomic_add_fetch (&mstats.alloc_bytes, bytes,
				    __ATOMIC_RELAXED);
		live = __atomic_add_fetch (&mstats.live_bytes, bytes,
					   __ATOMIC_RELAXED);
		stats_peak (&mstats.peak_bytes, live);
	}
}

static void stats_free (size_t bytes, int owns)
{
	__atomic_add_fetch (&mstats.free_count, 1, __ATOMIC_RELAXED);
	__atomic_sub_fetch (&mstats.live_handles, 1, __ATOMIC_RELAXED);
	if (owns && bytes) {
		__atomic_add_fetch (&mstats.free_bytes, bytes,
				    __ATOMIC_RELAXED);
		__atomic_sub_fetch (&mstats.live_bytes, bytes,
				    __ATOMIC_RELAXED);
	}
}

static void stats_realloc (size_t old_bytes, size_t new_bytes)
{
	__atomic_add_fetch (&mstats.realloc_count, 1, __ATOMIC_RELAXED);
	if (new_bytes > old_bytes) {
		size_t live = __atomic_add_fetch (&mstats.live_bytes,
						  new_bytes - old_bytes,
						  __ATOMIC_RELAXED);
		stats_peak (&mstats.peak_bytes, live);
	} else if (new_bytes < old_bytes) {
		__atomic_sub_fetch (&mstats.live_bytes, old_bytes - new_bytes,
				    __ATOMIC_RELAXED);
	}
}

/* Release accounting for handles freed by m_base_destruct(), which bypasses
   m_free() and therefore must not increment free_count. */
static void stats_forget (size_t bytes, int owns)
{
	__atomic_sub_fetch (&mstats.live_handles, 1, __ATOMIC_RELAXED);
	if (owns && bytes)
		__atomic_sub_fetch (&mstats.live_bytes, bytes,
				    __ATOMIC_RELAXED);
}

/* The master list and its slot 0 free list are internal bookkeeping; their
   reallocations must not pollute the application-facing realloc counter. */
static int stats_internal (lst_t lp)
{
	if (lp == &ML)
		return 1;
	return ML.data && ML.l > 0 && lp == lst (&ML, 0);
}

static void stats_reset (void)
{
	size_t live_handles =
		__atomic_load_n (&mstats.live_handles, __ATOMIC_RELAXED);
	size_t live_bytes =
		__atomic_load_n (&mstats.live_bytes, __ATOMIC_RELAXED);

	__atomic_store_n (&mstats.alloc_count, 0, __ATOMIC_RELAXED);
	__atomic_store_n (&mstats.free_count, 0, __ATOMIC_RELAXED);
	__atomic_store_n (&mstats.realloc_count, 0, __ATOMIC_RELAXED);
	__atomic_store_n (&mstats.alloc_bytes, 0, __ATOMIC_RELAXED);
	__atomic_store_n (&mstats.free_bytes, 0, __ATOMIC_RELAXED);
	__atomic_store_n (&mstats.peak_handles, live_handles, __ATOMIC_RELAXED);
	__atomic_store_n (&mstats.peak_bytes, live_bytes, __ATOMIC_RELAXED);
}
#endif

/* One locking core for both paths.
   die=1: invalid handle, UAF mismatch, unallocated/freed list -> ERR()+exit.
   die=0: same conditions set mls_errno and return NULL (used only by
	  m_is_freed, the query that must answer "is this handle dead?"
	  without exiting). */
static lst_t lock_handle_core (int m, int write, int die)
{
	int idx = REAL_HDL (m);
	int uaf = REAL_UAF (m);

	MLS_MASTER_ACQUIRE (write);
	if (idx < 0 || idx >= ML.l) {
		MLS_MASTER_UNLOCK ();
		if (die)
			ERR ("Invalid Handle %d", idx);
		mls_errno = MLS_EINVAL;
		return NULL;
	}
	lst_t lp = lst (&ML, idx);

	if (lp->uaf_protection != uaf) {
		MLS_MASTER_UNLOCK ();
		if (die)
			ERR ("uaf protection pattern does not match, "
			     "expected:%d, got:%d",
			     lp->uaf_protection, uaf);
		mls_errno = MLS_EUAF;
		return NULL;
	}

	/* data + free_hdl are checked under ml_lock, so they
	   cannot change concurrently. Returning lp with ml_lock still held
	   stops ML.data from being realloc'd (moved) under the caller. */
	if (lp->data == NULL) {
		MLS_MASTER_UNLOCK ();
		if (die)
			ERR ("List %d not allocated", REAL_HDL (m));
		mls_errno = MLS_EUAF;
		return NULL;
	}
	/* A handle is only accessible while its free callback runs (same
	   thread, exact handle); m_is_freed (die=0) always sees it as dead. */
	if (lp->free_hdl == NOHDL && (!die || freeing_handle != m)) {
		MLS_MASTER_UNLOCK ();
		if (die)
			ERR ("List %d is being freed", REAL_HDL (m));
		mls_errno = MLS_EUAF;
		return NULL;
	}
	return lp; /* ml_lock stays held until unlock_handle() */
}
lst_t lock_handle (int m, int write) { return lock_handle_core (m, write, 1); }
void unlock_handle (lst_t lp)
{
	(void)lp;
	MLS_MASTER_UNLOCK ();
}
/* Non-dying lock used only by m_is_freed(): never exits, sets mls_errno. */
lst_t lock_handle_safe (int m, int write)
{
	return lock_handle_core (m, write, 0);
}
/* Like lst_resize but returns -1 instead of calling ERR. */
static int lst_resize_safe (lst_t lp, size_t new_size)
{
	/* resizing foreign memory is a programmer error, not a handleable one
	 */
	if (lp->free_hdl & MFREE_NOALLOC)
		ERR ("List is marked as NOALLOC, unable to resize");
	size_t newSize = new_size * lp->w;
	size_t oldSize = lp->max * lp->w;
	if (new_size > 0 && newSize / new_size != lp->w) {
		mls_errno = MLS_EOVERFLOW;
		return -1;
	}
	char *newData = realloc (lp->data, newSize);
	if (!newData) {
		mls_errno = MLS_ENOMEM;
		return -1;
	}
	lp->data = newData;
	if (newSize > oldSize)
		memset (lp->data + oldSize, 0, newSize - oldSize);
	lp->max = new_size;
#ifdef MLS_DEBUG
	if (!stats_internal (lp))
		stats_realloc (oldSize, newSize);
#endif
	return 0;
}
/* Like lst_new but returns -1 on error instead of calling ERR. */
int lst_new_safe (lst_t lp, size_t n)
{
	size_t p = lp->l;
	size_t max = lp->max;
	if (p + n > max) {
		size_t newsiz = max + n;
		newsiz = increase_by_percent (newsiz, 50);
		if (lst_resize_safe (lp, newsiz) != 0)
			return -1;
	}
	lp->l += n;
	return (int)p;
}
/* Like lst_put but returns -1 on error instead of calling ERR. */
static int lst_put_safe (lst_t lp, const void *d)
{
	int p = lst_new_safe (lp, 1);
	if (p < 0)
		return -1;
	memcpy (lst (lp, p), d, lp->w);
	return p;
}
/* Like lst_write but returns -1 on error instead of calling ERR. */
int lst_write_safe (lst_t lp, size_t p, const void *data, size_t n)
{
	/* ponytail: NULL data is validated by the public wrappers via ERR. */
	if (p + n > lp->max && lst_resize_safe (lp, p + n) != 0)
		return -1;
	if (p + n > lp->l)
		lp->l = p + n;
	memcpy (lst (lp, p), data, n * lp->w);
	return 0;
}
/* Like lst_read but returns -1 on error instead of calling ERR. */
int lst_read_safe (lst_t l, size_t p, void **data, size_t n)
{
	if (p + n > l->l || data == NULL) {
		mls_errno = MLS_EBOUNDS;
		return -1;
	}
	if (*data == 0) {
		size_t alloc_size = l->w * n;
		if (n > 0 && alloc_size / n != l->w) {
			mls_errno = MLS_EOVERFLOW;
			return -1;
		}
		*data = malloc (alloc_size);
		if (!*data) {
			mls_errno = MLS_ENOMEM;
			return -1;
		}
	}
	memcpy (*data, lst (l, p), n * l->w);
	return 0;
}
/* Like lst_ins but reports OOM/overflow instead of dying.
   p > l is a parameter error and always dies. */
void *lst_ins_safe (lst_t lp, size_t p, size_t n)
{
	if (p > lp->l)
		ERR ("Wrong Arg p=%zu", p);
	size_t cnt = lp->l - p;
	if (lst_new_safe (lp, n) < 0)
		return NULL;
	if (cnt > 0)
		memmove (lst (lp, p + n), lst (lp, p), cnt * lp->w);
	memset (lst (lp, p), 0, n * lp->w);
	return lst (lp, p);
}
/**
 * Prints an error message with file and line information and terminates the
 * program. Sets the error_occurred flag for post-mortem analysis.
 *
 * @param line The line number where the error occurred.
 * @param file The source file where the error occurred.
 * @param function The function where the error occurred.
 * @param format The format string for the error message.
 */
void deb_err (int line, const char *file, const char *function,
	      const char *format, ...)
{
	__atomic_store_n (&error_occurred, 1, __ATOMIC_RELAXED);
	mls_errno = MLS_EINVAL;
	mls_errfunc = function;
	mls_errfile = file;
	mls_errline = line;
	va_list ap;
	char buf[1024];
	int err = errno;
	va_start (ap, format);
	vsnprintf (buf, sizeof (buf), format, ap);
	va_end (ap);
	fprintf (stderr, "\n[mls error] %s:%d %s(): %s\n", file, line, function,
		 buf);
	if (err)
		perror ("  system error");
	exit (1);
}
/**
 * Prints a warning message with file and line information.
 *
 * @param line The line number where the warning occurred.
 * @param file The source file where the warning occurred.
 * @param function The function where the warning occurred.
 * @param format The format string for the warning message.
 */
void deb_warn (int line, const char *file, const char *function,
	       const char *format, ...)
{
	va_list ap;
	char buf[1024];
	va_start (ap, format);
	vsnprintf (buf, sizeof (buf), format, ap);
	va_end (ap);
	fprintf (stderr, "[mls warn] %s:%d %s(): %s\n", file, line, function,
		 buf);
}
/**
 * Prints a trace message if the provided level is greater than or equal to
 * trace_level.
 *
 * @param l The trace level of this message.
 * @param line The line number where the trace occurred.
 * @param file The source file where the trace occurred.
 * @param function The function where the trace occurred.
 * @param format The format string for the trace message.
 */
void deb_trace (int l, int line, const char *file, const char *function,
		const char *format, ...)
{
	va_list ap;
	char buf[1024];
	va_start (ap, format);
	vsnprintf (buf, sizeof (buf), format, ap);
	va_end (ap);
	fprintf (stderr, "[mls trace %d] %s:%d %s(): %s\n", l, file, line,
		 function, buf);
}
const char *mls_errmsg (int code)
{
	switch (code) {
	case MLS_OK:
		return "Success";
	case MLS_EINVAL:
		return "Invalid handle";
	case MLS_EBOUNDS:
		return "Index out of bounds";
	case MLS_ENOMEM:
		return "Out of memory";
	case MLS_EUAF:
		return "Use-after-free detected";
	case MLS_EOVERFLOW:
		return "Integer overflow";
	default:
		return "Unknown error";
	}
}
/**
 * Report the pending mls_errno error with caller location and exit(1).
 * Used by the mls_must() macro; never returns.
 */
void _mls_die (int line, const char *file, const char *function)
{
	fprintf (stderr, "[mls error] %s:%d %s(): %s", file, line, function,
		 mls_errmsg (mls_errno));
	if (mls_errfunc && mls_errfunc[0])
		fprintf (stderr, " (in %s)", mls_errfunc);
	fprintf (stderr, "\n");
	exit (1);
}
/**
 * Returns a pointer to the element at the specified index in a list structure.
 *
 * @param l The list structure.
 * @param i The index of the element.
 * @return A pointer to the element data.
 */
void *lst (lst_t l, size_t i)
{
	if (!l->data)
		ERR ("Not init.");
	return &l->data[l->w * i];
}
/**
 * Resizes a list structure to a new maximum size.
 * Dies on error; lst_resize_safe() reports the error instead.
 *
 * @param lp Pointer to the list structure pointer.
 * @param new_size The new maximum number of elements.
 */
void lst_resize (lst_t lp, size_t new_size)
{
	if (lst_resize_safe (lp, new_size) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
}
/**
 * Creates a new list structure.
 *
 * @param l The list structure to initialize.
 * @param max The initial maximum number of elements.
 * @param w The width of each element in bytes.
 */
void lst_create (lst_t l, size_t max, size_t w)
{
	if (max == 0)
		max = 1;
	if (w == 0)
		w = 1;

	size_t alloc_size = max * w;
	if (alloc_size / max != w) {
		ERR ("Integer overflow in allocation");
	}

	l->max = max;
	l->l = 0;
	l->w = w;
	l->data = calloc (max, w);
	if (!l->data)
		ERR ("Out of Memory");
}
/**
 * Reserves space for n new elements in a list.
 * if no space left, increase max space by 50%
 *
 * @param lp Pointer to the list structure pointer.
 * @param n The number of elements to reserve.
 * @return The index of the first newly reserved element.
 */
int lst_new (lst_t lp, size_t n)
{
	int p = lst_new_safe (lp, n);
	if (p < 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return p;
}
/**
 * Appends an element to a list.
 *
 * @param lp Pointer to the list structure pointer.
 * @param d Pointer to the element data to append.
 * @return The index of the appended element.
 */
int lst_put (lst_t lp, const void *d)
{
	int p = lst_put_safe (lp, d);
	if (p < 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return p;
}
/**
 * Returns a pointer to the element at the specified index without using
 * allocated bounds checking this function allows to access all elementes in the
 * array. normaly the length (l) value is compared to the index, you need to
 * call m_setlen or use m_put which automatically increases the array length
 * value. lst_peek gives you access to all allocated memory postion in this
 * array
 *
 * @param l The list structure.
 * @param i The index of the element.
 * @return A pointer to the element data
 */
void *lst_peek (lst_t l, size_t i)
{
	if (i >= l->max)
		ERR ("index out of bound max=%zu index=%zu", l->max, i);
	return lst (l, i);
}
/* Like lst_remove but reports a bounds error instead of dying. */
int lst_remove_safe (lst_t lp, size_t p, size_t n)
{
	if (p > lp->l || n > lp->l - p) {
		mls_errno = MLS_EBOUNDS;
		return -1;
	}
	size_t w = lp->w;
	size_t move_n = lp->l - (p + n);
	if (move_n > 0)
		memmove (lst (lp, p), lst (lp, p + n), move_n * w);
	lp->l -= n;
	return 0;
}
/* Like lst_del but reports a bounds error instead of dying. */
int lst_del_safe (lst_t l, size_t p) { return lst_remove_safe (l, p, 1); }
/**
 * Deletes an element at the specified index from a list.
 *
 * @param l The list structure.
 * @param p The index of the element to delete.
 */
void lst_del (lst_t l, size_t p)
{
	if (lst_remove_safe (l, p, 1) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
}
/**
 * Removes n elements starting from the specified index from a list.
 *
 * @param lp Pointer to the list structure pointer.
 * @param p The starting index.
 * @param n The number of elements to remove.
 */
void lst_remove (lst_t lp, size_t p, size_t n)
{
	if (lst_remove_safe (lp, p, n) != 0)
		ERR ("Wrong Arg p=%zu n=%zu", p, n);
}
/**
 * Inserts n empty elements at the specified index in a list.
 *
 * @param lp Pointer to the list structure pointer.
 * @param p The insertion index.
 * @param n The number of elements to insert.
 * @return A pointer to the first newly inserted element.
 */
void *lst_ins (lst_t lp, size_t p, size_t n)
{
	void *r = lst_ins_safe (lp, p, n);
	if (!r)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return r;
}
/**
 * Iterates to the next element in a list.
 *
 * @param l The list structure.
 * @param p Pointer to the current index. Should be initialized to -1.
 * @param data Pointer to store the address of the next element.
 * @return 1 if an element was found, 0 otherwise.
 */
int lst_next (lst_t l, int *p, void *data)
{
	if (!l)
		return 0;
	(*p)++;
	if (*p < 0)
		ERR ("Wrong Arg p=%d", *p);
	if ((size_t)*p >= l->l)
		return 0;
	if (data)
		*(void **)data = lst (l, *p);
	return 1;
}
/**
 * Reads n elements from a list into a buffer.
 *
 * @param l The list structure.
 * @param p The starting index.
 * @param data Pointer to the destination buffer pointer. If *data is 0, a
 * buffer is allocated.
 * @param n The number of elements to read.
 * @return 0 on success.
 */
int lst_read (lst_t l, size_t p, void **data, size_t n)
{
	if (lst_read_safe (l, p, data, n) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return 0;
}
/**
 * Writes n elements from a buffer into a list at the specified index.
 *
 * @param lp Pointer to the list structure pointer.
 * @param p The starting index.
 * @param data Pointer to the source data buffer.
 * @param n The number of elements to write.
 * @return 0 on success.
 */
int lst_write (lst_t lp, size_t p, const void *data, size_t n)
{
	if (lst_write_safe (lp, p, data, n) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return 0;
}
/**
 * Internal function to retrieve a pointer to the list structure associated with
 * a handle. Performs validation checks for handle range, existence, and UAF
 * protection.
 * @param m The handle to look up.
 * @return A pointer to the list structure pointer in the master list.
 */

static inline lst_t get_list (int m)
{
	lst_t lp = lock_handle (m, 0);
	unlock_handle (lp);
	return lp;
}
/**
 * Public accessor for getting a list pointer from a handle.
 *
 * @param r The handle.
 * @return A pointer to the list structure pointer.
 */
lst_t exported_get_list (int r) { return get_list (r); }
lst_t mls_lock_handle (int m, int write) { return lock_handle (m, write); }
void mls_unlock_handle (lst_t lp) { unlock_handle (lp); }
int new_list (const char *buf, size_t len, size_t max, size_t w, int hdl)
{
	MLS_MASTER_LOCK ();
	int hcode = hdl & MFREE_MASK;
	if (hcode && (size_t)hcode >= m_len (FH))
		ERR ("no such handler: %d", hdl);
	int h = get_free_hdl ();
	lst_t lp = (lst_t)lst (&ML, h);
	lp->w = w;
	lp->data = (char *)buf;
	lp->max = max;
	lp->l = len;
	lp->free_hdl = hdl;
	lp->uaf_protection = UAF_PROTECTION;
#ifdef MLS_DEBUG
	stats_alloc (max * w, !(hdl & MFREE_NOALLOC));
#endif
	TRACE (1, "Created: %d  %s", h, (hdl & MFREE_NOALLOC) ? "" : "+BUF");
	int ret = (h) | (((int)(lp->uaf_protection) << 24));
	MLS_MASTER_UNLOCK ();
	return ret;
}
int last_created_hdl = -1;
/* find free handle slot or create a new slot and return slot number */
static int get_free_hdl (void)
{
	lst_t lp = lst (&ML, 0);
	if (lp->l > 0) {
		last_created_hdl = *(int *)lst (lp, lp->l - 1);
		lp->l--;
	} else {
		last_created_hdl = lst_new (&ML, 1);
	}

	return last_created_hdl;
}
static char noalloc_placeholder[1];
/**
 * Non-aborting version of m_alloc(): returns -1 and sets mls_errno on
 * OOM or size overflow. A bad free-handler ID is a parameter error and
 * still exits.
 *
 * @param max Initial maximum elements.
 * @param w Width of each element in bytes.
 * @param hfree The ID of the registered free handler to use.
 * @return A new 1-based MLS handle, or -1 on error.
 */
int m_alloc_safe (size_t max, size_t w, uint8_t hfree)
{
	if (max == 0)
		max = 1;
	if (w == 0)
		w = 1;
	char *data = noalloc_placeholder;
	if (!(hfree & MFREE_NOALLOC)) {
		size_t alloc_size = max * w;
		if (alloc_size / max != w) {
			mls_errno = MLS_EOVERFLOW;
			return -1;
		}
		data = calloc (max, w);
		if (!data) {
			mls_errno = MLS_ENOMEM;
			return -1;
		}
	} else {
		/* no owned buffer yet: m_set_data() attaches caller memory;
		   max=0 makes any write/resize hit the NOALLOC guard */
		max = 0;
	}
	return new_list (data, 0, max, w, hfree);
}
int m_alloc (size_t max, size_t w, uint8_t hfree)
{
	int h = m_alloc_safe (max, w, hfree);
	if (h < 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return h;
}
/**
 * Creates a new MLS handle with the default free handler (MFREE).
 *
 * @param max Initial maximum elements.
 * @param w Width of each element.
 * @return A new handle.
 */
int m_create (size_t max, size_t w) { return m_alloc (max, w, MFREE); }

int m_create_safe (size_t max, size_t w)
{
	return m_alloc_safe (max, w, MFREE);
}
/**
 * Frees an MLS handle and its associated list data.
 * The handle is marked as freed and returned to the free list for reuse.
 * Handles with MFREE_NODESTRUCT will not be touched - useful if you want to
 * make sure that the memory stays allocated forever and the list never gets
 * destroyed
 *
 * @param m The handle to free.
 * @return 0 on success.
 */
int m_free (int m)
{
	int realh = REAL_HDL (m);
	TRACE (1, "RH: %d, Hdl: %d", realh, m);
	if (m <= 0) /* m_free is safe on invalid handles (0 and error -1) */
		return 0;
	lst_t lp = lock_handle (m, 1);
	int freehdl = lp->free_hdl;
	int hdl = freehdl & MFREE_MASK;

	if (freehdl == 255 || (freehdl & MFREE_NODESTRUCT)) {
		unlock_handle (lp);
		return 0;
	}
	if (hdl == 0)
		goto simple_free;

	/* special free handler: handler lookup is a nested read under the
	   held write lock; only the callback itself runs unlocked. */
	if (hdl >= m_len (FH)) {
		unlock_handle (lp);
		ERR ("no such handler: %d, List:%d", hdl, realh);
	}
	free_fn_t xfree = *(free_fn_t *)mls (FH, hdl);
	lp->free_hdl = 255; /* Mark handle as being freed */
	if (xfree) {
		unlock_handle (lp);
		int prev_freeing_handle = freeing_handle;
		freeing_handle = m;
		xfree (m);
		lp = lock_handle (m, 1);
		freeing_handle = prev_freeing_handle;
	}

simple_free : {
#ifdef MLS_DEBUG
	int owns = !(freehdl & MFREE_NOALLOC);
	size_t freed_bytes = owns ? lp->max * lp->w : 0;
#endif
	if (!(freehdl & MFREE_NOALLOC)) {
#ifdef MLS_DEBUG
		if (lp->data && lp->max > 0)
			memset (lp->data, 0, lp->max * lp->w);
#endif
		free (lp->data);
	}
	lp->data = 0;
	lp->free_hdl = 255;
	/* Push slot + bump UAF while the write lock is still held;
	   mls_on_free runs after unlock. */
	lst_put ((lst_t)ML.data, &realh);
	UAF_PROTECTION = (UAF_PROTECTION + 1) & 0x7f;
	unlock_handle (lp);
#ifdef MLS_DEBUG
	stats_free (freed_bytes, owns);
#endif
}
	if (mls_on_free)
		mls_on_free (realh);
	TRACE (1, "freed: %d, Hdl: %d", realh, m);
	return 0;
}
/**
 * Returns the number of elements in the list associated with a handle.
 *
 * @param m The handle.
 * @return The number of elements.
 */
size_t m_len (int m)
{
	if (m <= 0)
		return 0;
	lst_t lp = lock_handle (m, 0);
	size_t len = lp->l;
	unlock_handle (lp);
	return len;
}
/**
 * Returns a pointer to the raw data buffer of the list associated with a
 * handle.
 *
 * @param m The handle.
 * @return A pointer to the data buffer, or NULL if handle is invalid.
 */
void *m_buf (int m)
{
	if (m <= 0)
		return NULL;
	return m_peek (m, 0);
}
/**
 * Returns a pointer to the element at the specified index with bounds checking.
 *
 * @param m The handle.
 * @param i The index.
 * @return A pointer to the element.
 */
void *mls (int m, size_t i)
{
	if (m <= 0)
		return NULL;
	void *ret = mls_safe (m, i);
	if (!ret)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return ret;
}
/**
 * Non-aborting version of mls(). Returns NULL on any error and sets mls_errno.
 *
 * @param m The handle.
 * @param i The index.
 * @return A pointer to the element, or NULL on error.
 */
void *mls_safe (int m, size_t i)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return NULL;
	}
	lst_t lp = lock_handle (m, 0);
	if (i >= lp->l) {
		mls_errno = MLS_EBOUNDS;
		unlock_handle (lp);
		return NULL;
	}
	void *ret = lst (lp, i);
	unlock_handle (lp);
	return ret;
}
/**
 * Iterates through the elements of a handle's list.
 *
 * @param m The handle.
 * @param p Pointer to the current index.
 * @param d Pointer to store the address of the next element.
 * @return 1 if an element was found, 0 otherwise.
 */
int m_next (int m, int *p, void *d)
{
	if (m <= 0)
		return 0;
	lst_t lp = lock_handle (m, 0);
	int ret = lst_next (lp, p, d);
	unlock_handle (lp);
	return ret;
}
/**
 * Appends an element to a handle's list.
 *
 * @param m The handle.
 * @param data Pointer to the element data to append.
 * @return The index of the appended element.
 */
int m_put (int m, const void *data)
{
	if (m <= 0)
		return -1;
	int p = m_put_safe (m, data);
	if (p < 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return p;
}
/**
 * Non-aborting version of m_put(). Returns -1 on error and sets mls_errno.
 *
 * @param m The handle.
 * @param data Pointer to the element data to append.
 * @return The index of the appended element, or -1 on error.
 */
int m_put_safe (int m, const void *data)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	if (!data)
		ERR ("Wrong arguments");
	lst_t lp = lock_handle (m, 1);
	int p = lst_put_safe (lp, data);
	unlock_handle (lp);
	return p;
}
/**
 * Sets the logical length of a handle's list.
 *
 * @param m The handle.
 * @param len The new length.
 * @return 0 on success.
 */
int m_setlen (int m, size_t len)
{
	if (m <= 0)
		return -1;
	if (m_setlen_safe (m, len) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return 0;
}
/**
 * Non-aborting version of m_setlen(). Returns -1 on error and sets mls_errno.
 *
 * @param m The handle.
 * @param len The new length.
 * @return 0 on success, -1 on error.
 */
int m_setlen_safe (int m, size_t len)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	lst_t lp = lock_handle (m, 1);
	if (len > lp->max && lst_resize_safe (lp, len) != 0) {
		unlock_handle (lp);
		return -1;
	}
	lp->l = len;
	unlock_handle (lp);
	return 0;
}
/**
 * Writes data to a handle's list starting at a specific index.
 * Resizes the list if necessary.
 *
 * @param m The handle.
 * @param p The starting index.
 * @param data Pointer to the source data.
 * @param n The number of elements to write.
 * @return 0 on success.
 */
int m_write (int m, size_t p, const void *data, size_t n)
{
	if (m <= 0)
		return -1;
	int ret = m_write_safe (m, p, data, n);
	if (ret != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return ret;
}
/**
 * Non-aborting version of m_write(). Returns -1 on error and sets mls_errno.
 *
 * @param m The handle.
 * @param p The starting index.
 * @param data Pointer to the source data.
 * @param n The number of elements to write.
 * @return 0 on success, -1 on error.
 */
int m_write_safe (int m, size_t p, const void *data, size_t n)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	if (!data)
		ERR ("Wrong arguments");
	if (p + n < p) {
		mls_errno = MLS_EOVERFLOW;
		return -1;
	}
	lst_t lp = lock_handle (m, 1);
	int ret = lst_write_safe (lp, p, data, n);
	unlock_handle (lp);
	return ret;
}
/**
 * Returns a pointer to the element at the specified index without bounds
 * checking.
 *
 * @param m The handle.
 * @param i The index.
 * @return A pointer to the element, or NULL if index is out of bounds.
 */
void *m_peek (int m, size_t i)
{
	if (m <= 0)
		return NULL;
	lst_t lp = lock_handle (m, 0);
	void *ret = lst_peek (lp, i);
	unlock_handle (lp);
	return ret;
}
/**
 * Returns the width of each element in a handle's list in bytes.
 *
 * @param m The handle.
 * @return The element width.
 */
size_t m_width (int m)
{
	if (m <= 0)
		return 0;
	lst_t lp = lock_handle (m, 0);
	size_t width = lp->w;
	unlock_handle (lp);
	return width;
}
/**
 * Resizes the allocated capacity of a handle's list.
 *
 * @param m The handle.
 * @param new_size The new maximum number of elements.
 */
int m_resize_safe (int m, size_t new_size)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	lst_t lp = lock_handle (m, 1);
	int ret = lst_resize_safe (lp, new_size);
	unlock_handle (lp);
	return ret;
}
void m_resize (int m, size_t new_size)
{
	if (m <= 0)
		return;
	if (m_resize_safe (m, new_size) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
}

/**
 * Copies a snapshot of the allocation counters into @p out.
 * Counters are maintained only in debug builds (-DMLS_DEBUG); in a release
 * build the structure is zero-filled.
 *
 * @param out Destination structure. NULL is ignored.
 */
void m_stats (struct mls_stats_st *out)
{
	if (!out)
		return;
#ifdef MLS_DEBUG
	out->alloc_count =
		__atomic_load_n (&mstats.alloc_count, __ATOMIC_RELAXED);
	out->free_count =
		__atomic_load_n (&mstats.free_count, __ATOMIC_RELAXED);
	out->realloc_count =
		__atomic_load_n (&mstats.realloc_count, __ATOMIC_RELAXED);
	out->alloc_bytes =
		__atomic_load_n (&mstats.alloc_bytes, __ATOMIC_RELAXED);
	out->free_bytes =
		__atomic_load_n (&mstats.free_bytes, __ATOMIC_RELAXED);
	out->live_handles =
		__atomic_load_n (&mstats.live_handles, __ATOMIC_RELAXED);
	out->peak_handles =
		__atomic_load_n (&mstats.peak_handles, __ATOMIC_RELAXED);
	out->live_bytes =
		__atomic_load_n (&mstats.live_bytes, __ATOMIC_RELAXED);
	out->peak_bytes =
		__atomic_load_n (&mstats.peak_bytes, __ATOMIC_RELAXED);
#else
	memset (out, 0, sizeof (*out));
#endif
}
/**
 * Resets the cumulative allocation counters. Live handle/byte counters keep
 * their current values; peak values restart at the current live values.
 * No-op in release builds.
 */
void m_stats_reset (void)
{
#ifdef MLS_DEBUG
	stats_reset ();
#endif
}
/**
 * Prints the allocation counters to @p fp. In a release build this only
 * reports that instrumentation is disabled.
 *
 * @param fp Output stream (stderr if NULL).
 */
void m_stats_print (FILE *fp)
{
	if (!fp)
		fp = stderr;
#ifdef MLS_DEBUG
	struct mls_stats_st s;

	m_stats (&s);
	fprintf (fp,
		 "[mls stats] alloc=%zu free=%zu realloc=%zu "
		 "live_handles=%zu peak_handles=%zu\n"
		 "            bytes: alloc=%zu free=%zu live=%zu peak=%zu\n",
		 s.alloc_count, s.free_count, s.realloc_count, s.live_handles,
		 s.peak_handles, s.alloc_bytes, s.free_bytes, s.live_bytes,
		 s.peak_bytes);
#else
	fprintf (fp, "[mls stats] not instrumented (build with -DMLS_DEBUG)\n");
#endif
}

/* ---- Debug layer (base self-contained) ---------------------------------- */

struct lst_owner_st {
	int allocated;
	const char *fn, *fun;
	int ln;
	/* Lifecycle is tracked separately from the creation line so a debug
	 * wrapper called with a negative line number (unknown location) can
	 * never turn a valid ln into a negative "freed" marker. */
	int freed;
	int free_ln;
	const char *free_fn, *free_fun;
};
typedef struct lst_owner_st lst_owner;

struct debug_info_st {
	char msg[500];
	const char *me, *fn, *fun;
	int ln, args, handle, index;
	const void *data;
};
static int DEB = 0; /* debug ownership list */
static struct debug_info_st debi;

void _mlsdb_caller (const char *me, int ln, const char *fn, const char *fun,
		    int args, int handle, int index, const void *data)
{
	debi.me = me;
	debi.ln =
		(ln >= 0) ? ln : 0; /* never record an unknown/negative line */
	debi.fn = fn;
	debi.fun = fun;
	debi.args = args;
	debi.handle = handle;
	debi.index = index;
	debi.data = data;
}

#ifdef MLS_DEBUG
static void perr (const char *format, ...)
{
	va_list argptr;
	va_start (argptr, format);
	vfprintf (stderr, format, argptr);
	fputc ('\n', stderr);
	va_end (argptr);
}

static int _mlsdb_check_handle (void)
{
	lst_t lp;
	lst_owner *o;
	int orig = debi.handle;
	int h = REAL_HDL (orig);
	int uaf = REAL_UAF (orig);

	perr ("  Handle:    %d (UAF protection: %d)", h, uaf);

	if (h < 0 || h >= m_len (DEB)) {
		perr ("  Status:    Handle out of range (max=%d)", m_len (DEB));
		return -1;
	}

	lp = (lst_t)lst (&ML, h);
	if (lp->data == NULL) {
		perr ("  Status:    List base address for handle %d is not "
		      "allocated",
		      h);
	} else {
		if ((*lp).uaf_protection != uaf) {
			perr ("  Status:    uaf protection pattern does not "
			      "match, expected:%d, got:%d",
			      (*lp).uaf_protection, uaf);
			return -1;
		}
	}

	o = (lst_owner *)mls (DEB, h);
	if (!o || o->allocated != 42) {
		perr ("  Status:    Array was not allocated");
		return -1;
	}

	if (o->freed) {
		if (o->free_ln > 0)
			perr ("  Status:    Previously removed by %s() at "
			      "%s:%d",
			      o->free_fun ? o->free_fun : "?",
			      o->free_fn ? o->free_fn : "?", o->free_ln);
		else
			perr ("  Status:    Previously removed");
		return -1;
	}

	perr ("  Created by: %s() at %s:%d", o->fun, o->fn, o->ln);

	if (lp) {
		perr ("  Metadata:  struct=%p, data=%p, width=%d\n"
		      "  Buffer:    used=%d, max=%d",
		      lp, (*lp).data, (*lp).w, (*lp).l, (*lp).max);
	}

	return 0;
}

static int _mlsdb_check_index (void)
{
	int i = debi.index, h = debi.handle;
	if (i < -1) {
		perr ("  Index:     %d is invalid (must be >= -1)", i);
		return -1;
	}

	if (i >= m_len (h)) {
		perr ("  Index:     %d is out of bounds (len=%d)", i,
		      m_len (h));
		return -1;
	}

	return 0;
}

static void exit_error (void)
{
	if (!__atomic_load_n (&error_occurred, __ATOMIC_RELAXED) || !debi.me)
		return;

	perr ("\n[mls post-mortem analysis]");
	perr ("  Operation: %s()", debi.me);
	perr ("  Context:   Called from %s() at %s:%d", debi.fun, debi.fn,
	      debi.ln);

	if (!ML.data) {
		perr ("  Status:    m_init not called");
		return;
	}

	if (debi.args & 1)
		if (_mlsdb_check_handle ())
			return;

	if (debi.args & 2)
		if (_mlsdb_check_index ())
			return;

	if (debi.args & 4)
		if (debi.data == NULL) {
			perr ("No Ptr to Data given.");
			return;
		}
}

int _mlsdb_active (void) { return DEB != 0; }

void _mlsdb_mark_freed (int realhdl)
{
	if (!DEB)
		return;
	lst_t dl = lock_handle (DEB, 1);
	if ((size_t)realhdl < dl->l) {
		lst_owner *o = (lst_owner *)lst (dl, (size_t)realhdl);
		o->freed = 1;
		o->free_ln = 0;
	}
	unlock_handle (dl);
}

static void debug_on_free (int realhdl) { _mlsdb_mark_freed (realhdl); }

static void _mlsdb_teardown (void)
{
	lst_owner *o;
	int i;
	if (!DEB)
		return;
	for (i = -1; m_next (DEB, &i, &o);) {
		if (o->allocated == 42 && !o->freed) {
			WARN ("[%s:%d] [%s]: %d still allocated", o->fn, o->ln,
			      o->fun, i);
		}
	}
	mls_on_free = 0; /* no hook while freeing DEB itself */
	m_free (DEB);
	DEB = 0;
	debi.me = NULL;
}

void _debug_create_list (int m_uaf, const char *dfunc, int ln, const char *fn,
			 const char *fun)
{
	_mlsdb_caller (dfunc, ln, fn, fun, 0, 0, 0, 0);
	int m = REAL_HDL (m_uaf);
	lst_t dl = lock_handle (DEB, 1);
	size_t need = (size_t)m + 1;
	if (need > dl->l) {
		if (need > dl->max && lst_resize_safe (dl, need) != 0) {
			unlock_handle (dl);
			ERR ("cannot grow debug list");
		}
		dl->l = need;
	}

	lst_owner *lo = (lst_owner *)lst (dl, (size_t)m);
	/* An unknown (negative) line must not overwrite a real debug line. */
	lo->ln = (ln >= 0) ? ln : 0;
	lo->fn = fn;
	lo->fun = fun;
	lo->allocated = 42;
	lo->freed = 0;
	lo->free_ln = 0;
	lo->free_fn = NULL;
	lo->free_fun = NULL;
	TRACE (1, "[%s:%d] [%s] %s(): New: %d (real: %d)", fn, lo->ln, fun,
	       dfunc, m_uaf, m);
	unlock_handle (dl);
}

int _m_alloc (int ln, const char *fn, const char *fun, size_t n, size_t w,
	      uint8_t hfree)
{
	int m_uaf = m_alloc (n, w, hfree);
	_debug_create_list (m_uaf, __FUNCTION__, ln, fn, fun);
	return m_uaf;
}

int _m_free (int ln, const char *fn, const char *fun, int m)
{
	int h = REAL_HDL (m);

	TRACE (1, "[DEBUG] Free List %d", h);

	if (!h)
		return 0;

	_mlsdb_caller (__FUNCTION__, ln, fn, fun, 1, m, 0, 0);
	m_free (m);

	lst_t dl = lock_handle (DEB, 1);
	if ((size_t)h >= dl->l) {
		unlock_handle (dl);
		WARN ("h=%d not in debug list", h);
		return 0;
	}

	lst_owner *o = (lst_owner *)lst (dl, (size_t)h);
	/* Keep the creation line intact; lifecycle lives in `freed`.  A
	 * negative ln means "unknown call site" and must not clobber it. */
	o->freed = 1;
	o->free_ln = (ln >= 0) ? ln : 0;
	o->free_fun = fun;
	o->free_fn = fn;
	unlock_handle (dl);

	return 0;
}

void *_mls (int ln, const char *fn, const char *fun, int h, size_t i)
{
	_mlsdb_caller (__FUNCTION__, ln, fn, fun, 3, h, (int)i, 0);
	return mls (h, i);
}

int _m_put (int ln, const char *fn, const char *fun, int h, const void *d)
{
	_mlsdb_caller (__FUNCTION__, ln, fn, fun, 5, h, 0, d);
	return m_put (h, d);
}

int _m_next (int ln, const char *fn, const char *fun, int h, int *i, void *d)
{
	_mlsdb_caller (__FUNCTION__, ln, fn, fun, 7, h, i ? *i : -1, d);
	return m_next (h, i, d);
}

void *_m_buf (int ln, const char *fn, const char *fun, int m)
{
	if (!m)
		return 0;
	_mlsdb_caller (__FUNCTION__, ln, fn, fun, 3, m, 0, 0);
	return m_buf (m);
}

int _m_create (int ln, const char *fn, const char *fun, size_t n, size_t w)
{
	return _m_alloc (ln, fn, fun, n, w, MFREE);
}
#endif

size_t m_count_allocated (void)
{
	size_t count = 0;
	MLS_MASTER_RLOCK ();
	if (!ML.data) {
		MLS_MASTER_UNLOCK ();
		return 0;
	}
	for (int idx = 1; idx < ML.l; idx++) {
		lst_t l = lst (&ML, idx);
		if (l->data && l->free_hdl != NOHDL)
			count++;
	}
	MLS_MASTER_UNLOCK ();
	return count;
}

size_t m_total_bytes (void)
{
	size_t total = 0;
	MLS_MASTER_RLOCK ();
	if (!ML.data) {
		MLS_MASTER_UNLOCK ();
		return 0;
	}
	for (int idx = 1; idx < ML.l; idx++) {
		lst_t l = lst (&ML, idx);
		if (l->data && l->free_hdl != NOHDL &&
		    !(l->free_hdl & MFREE_NOALLOC))
			total += l->max * l->w;
	}
	MLS_MASTER_UNLOCK ();
	return total;
}

size_t m_peak_handles (void)
{
	MLS_MASTER_RLOCK ();
	size_t slots = (size_t)ML.l;
	MLS_MASTER_UNLOCK ();
	return slots;
}

void m_debug_print (FILE *fp)
{
	if (!fp)
		fp = stderr;
	MLS_MASTER_RLOCK ();
	if (!ML.data) {
		fprintf (fp, "[mls] not initialized\n");
		MLS_MASTER_UNLOCK ();
		return;
	}
	fprintf (fp, "[mls] slots=%zu\n", (size_t)ML.l);
#ifdef MLS_DEBUG
	m_stats_print (fp);
#endif
	fprintf (fp, "%-6s  %-10s  %-5s %-8s %-8s %s\n", "Idx", "Handle",
		 "Type", "Len", "Cap", "Data");
	for (int idx = 0; idx < ML.l; idx++) {
		lst_t l = lst (&ML, idx);
		if (l->data && l->free_hdl != NOHDL) {
			int h = (int)((unsigned int)idx) |
				((int)(l->uaf_protection) << 24);
			fprintf (fp, "%-6d  0x%08X  0x%02X %-8zu %-8zu %p\n",
				 idx, h, l->free_hdl, l->l, l->max,
				 (void *)l->data);
		}
	}
	MLS_MASTER_UNLOCK ();
}

int m_debug_owner_line (int m)
{
	if (!DEB || !m)
		return -1;
	int h = REAL_HDL (m);
	if (h <= 0)
		return -1;
	lst_t dl = lock_handle (DEB, 0);
	int ret = -1;
	if ((size_t)h < dl->l) {
		lst_owner *o = (lst_owner *)lst (dl, (size_t)h);
		if (o->allocated == 42)
			ret = o->ln;
	}
	unlock_handle (dl);
	return ret;
}

int m_debug_owner_freed (int m)
{
	if (!DEB || !m)
		return 0;
	int h = REAL_HDL (m);
	if (h <= 0)
		return 0;
	lst_t dl = lock_handle (DEB, 0);
	int ret = 0;
	if ((size_t)h < dl->l) {
		lst_owner *o = (lst_owner *)lst (dl, (size_t)h);
		ret = o->allocated == 42 && o->freed;
	}
	unlock_handle (dl);
	return ret;
}

/**
 * Initializes the core MLS system: master handle list + free list only.
 * Ext state (const-string map, free-handler table) is set up separately by
 * mls_ext (see m_init()).
 *
 * @return 0 on success.
 */
int m_base_init ()
{
#if MLS_THREAD_SAFE
	ml_lock_init ();
#endif
	MLS_MASTER_LOCK ();
	if (ML.data) {
		MLS_MASTER_UNLOCK ();
		return 0;
	}

#ifdef MLS_DEBUG
	stats_reset ();
#endif
	/* Seed the UAF tag without touching the application's rand() state. */
	UAF_PROTECTION =
		(int)(((uintptr_t)&ML ^ (uintptr_t)time (NULL))) & 0x7f;

	lst_create (&ML, 100, sizeof (struct ls_st));
	lst_t lp = lst (&ML, lst_new (&ML, 1));
	lst_create (lp, 100, sizeof (int));
	MLS_MASTER_UNLOCK ();

	FH = m_alloc (10, sizeof (void *), 0);
#ifdef MLS_DEBUG
	DEB = m_create (100, sizeof (lst_owner));
	mls_on_free = debug_on_free;
	atexit (exit_error);
#endif
	return 0;
}

/**
 * Destroys the core MLS system: frees all remaining handle data and the
 * master list. Does not touch ext state.
 */
void m_base_destruct ()
{
	int idx;
	lst_t d;
#ifdef MLS_DEBUG
	_mlsdb_teardown ();
#endif
	MLS_MASTER_LOCK ();
	if (!ML.data)
		ERR ("Not Init.");
	idx = -1;
	while (lst_next (&ML, &idx, &d)) {
#ifdef MLS_DEBUG
		if (idx > 0 && d && d->data && d->free_hdl != 255)
			stats_forget (d->max * d->w,
				      !(d->free_hdl & MFREE_NOALLOC));
#endif
		if (d && d->data && !(d->free_hdl & MFREE_NOALLOC)) {
			TRACE (1, "%d Free", idx);
			free (d->data);
			d->data = 0;
		} else
			TRACE (1, "%d", idx);
	}

	if (ML.data) {
		free (ML.data);
		ML.data = 0;
	}
	UAF_PROTECTION = 0;
	MLS_MASTER_UNLOCK ();
}
