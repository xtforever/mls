/* disable macros to override m_alloc, ... */
#define MLS_DEBUG_DISABLE
#include "mls_ext.h"
#include "mls_internal.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int CS_MAP = 0;
static int CS_ZERO = 0;

/* Return the char buffer of a string handle. The zero-termination debug
   check reads data and length from a single locked snapshot, so it neither
   races with a concurrent realloc nor reports false positives. */
char *m_str (int m)
{
	if (m_is_freed (m) || m_len (m) == 0)
		return "";
	lst_t lp = lock_handle (m, 0);
	char *s = (char *)lp->data;
#ifdef MLS_DEBUG
	if (lp->l > 0 && s[lp->l - 1] != 0) {
		unlock_handle (lp);
		ERR ("handle %d not zero terminated", m);
	}
#endif
	unlock_handle (lp);
	return s;
}

/* prototypes */
int m_binsert (int buf, const void *data,
	       int (*cmpf) (const void *data, const void *buf_elem),
	       int with_duplicates);
int m_binsert2 (int buf, const void *data,
		int (*cmpf) (const void *data, const void *buf_elem),
		int with_duplicates, int with_copy);
int m_bsearch (const void *key, int list,
	       int (*compar) (const void *, const void *));
/**
 * same as m_free_strings to be used as a custom free handler.
 *
 * @param h The handle being freed.
 */
static void free_strings_wrap (int h)
{
	int p;
	char **d;
	m_foreach (h, p, d)
	{
		if (*d) {
			free (*d);
			*d = NULL;
		}
	}
}
/**
 * Custom free handler that recursively frees MLS handles stored in a list.
 *
 * @param h The handle being freed.
 */
static void free_list_wrap (int h)
{
	TRACE (1, "HDL:%d", REAL_HDL (h));
	int p, *d;
	m_foreach (h, p, d)
	{
		/* what happens when a list is inserted twice ?
		   can we check if we freed the list? then it is not an error.
		   right now, we just ignore double-free error
		 */
		if (m_is_freed (*d)) {
			TRACE (1, "not freeing list %d allready freed", *d);
		} else {
#ifdef MLS_DEBUG
			_m_free (__LINE__, __FILE__, __FUNCTION__, (*d));
#else
			m_free (*d);
#endif
		}
	}
}
void set_free_protection (int h, int p)
{
	lst_t lp = lock_handle (h, 1);
	lp->free_hdl |= p;
	unlock_handle (lp);
}
void unset_free_protection (int h, int p)
{
	lst_t lp = lock_handle (h, 1);
	lp->free_hdl &= ~(p);
	unlock_handle (lp);
}
static int mscmpc (const void *a, const void *b)
{
	const char *s0 = a;
	const int *d = b;
	const char *s1 = m_str (*d);
	return strncmp (s0, s1, m_len (*d));
}
/* Compare a C-string key (a) against a char* list element (b). Used by
 * m_bsearch/m_binsert2 over a sorted string list. */
static int cmp_str_elem (const void *a, const void *b)
{
	return strcmp ((const char *)a, *(char *const *)b);
}
int m_binsert2 (int buf, const void *data,
		int (*cmpf) (const void *data, const void *buf_elem),
		int with_duplicates, int with_copy);
/**
 * Looks up or creates a constant string from a C-style string.
 *
 * @param s The C-style string.
 * @param copy_string If non-zero, duplicates the string; if zero, uses
 * zero-copy interning.
 * @return The handle of the constant string.
 */
int conststr_lookup_c (const char *s, int copy_string)
{
	if (!s || !*s)
		return CS_ZERO;

	CS_MAP_LOCK ();
	int p = m_binsert2 (CS_MAP, s, mscmpc, 0, 0);
	if (p < 0) {
		CS_MAP_UNLOCK ();
		return INT (CS_MAP, (-p) - 1);
	}

	int hdl;
	int len = strlen (s) + 1;
	if (copy_string) {
		s = strdup (s);
		hdl = MFREE_NODESTRUCT;
	} else
		hdl = MFREE_NODESTRUCT | MFREE_NOALLOC;

	int ret = INT (CS_MAP, p) = new_list (s, len, len, 1, hdl);
	CS_MAP_UNLOCK ();
	return ret;
}
/**
 * Looks up or creates a constant string from an existing string buffer.
 *
 * @param s Handle of the source string buffer.
 * @return The handle of the constant string.
 */
int conststr_lookup (int s) { return conststr_lookup_c (m_str (s), 1); }
/**
 * Non-inserting lookup of a constant string.
 *
 * Unlike conststr_lookup_c() this never adds a new entry.  It exists for the
 * historic conststr_find_c() API used by XTCW.
 *
 * @param s The C-style string.
 * @return The handle of the registered string, or 0 if it is not present.
 */
int conststr_find_c (const char *s)
{
	if (!s || !*s)
		return CS_ZERO;
	CS_MAP_LOCK ();
	int p = m_bsearch (s, CS_MAP, mscmpc);
	int ret = p < 0 ? 0 : INT (CS_MAP, p);
	CS_MAP_UNLOCK ();
	return ret;
}
/**
 * Reports the size of the constant string table at TRACE level 4.
 */
void conststr_stats (void)
{
	int len, *d, p;
	int cnt = (int)m_len (CS_MAP);
	TRACE (4, "Count: %d", cnt);
	len = cnt * (int)(sizeof (int) + sizeof (struct ls_st));
	m_foreach (CS_MAP, p, d) { len += (int)m_len (*d); }
	TRACE (4, "Memory: %d", len);
}
/**
 * Formatted creation of a constant string.
 *
 * @param format Format string.
 * @param ... Arguments.
 * @return The handle of the constant string.
 */
int cs_printf (const char *format, ...)
{
	int p;
	char *s;
	va_list ap;
	va_start (ap, format);
	int len = vasprintf (&s, format, ap);
	va_end (ap);

	p = m_binsert (CS_MAP, s, mscmpc, 0);
	if (p < 0) {
		free (s);
		return INT (CS_MAP, (-p) - 1);
	}
	return new_list (s, len + 1, len + 1, 1,
			 MFREE_NODESTRUCT | MFREE_NOALLOC);
}
/* make a constant string handle from a constant c string */
int s_ccstr (const char *s) { return conststr_lookup_c (s, 0); }
/* make a constant string handle from a c string */
int s_cstrdup (const char *s) { return conststr_lookup_c (s, 1); }
/* wrap a string  list into a mls string list */
int m_wrapstrings (char **list, int nelem)
{
	return new_list ((char *)list, nelem, nelem, sizeof (char *),
			 MFREE_NOALLOC);
}
/* wrap a int  list into a mls string list */
int m_wrapints (int *list, int nelem)
{
	return new_list ((char *)list, nelem, nelem, sizeof (int),
			 MFREE_NOALLOC);
}
int m_wrapcstr (char *s)
{
	int len = strlen (s) + 1;
	return new_list (s, len, len, 1, MFREE_NOALLOC);
}
/* zero-copy wrap a c-string array into an m-array of string handles
   (MFREE_EACH: free the result with m_free(); the strings are owned by the
   caller and must outlive the list). The result feeds s_implode_q(). */
int m_wrapstrhandles (const char **list, int nelem)
{
	int m = m_alloc (nelem > 0 ? nelem : 1, sizeof (int), MFREE_EACH);
	if (list)
		for (int i = 0; i < nelem; i++) {
			int h = list[i] ? m_wrapcstr ((char *)list[i])
					: s_ccstr ("");
			m_put (m, &h);
		}
	return m;
}
/**
 * Initializes the MLS library system.
 * Allocates the master handle list and registers default free handlers.
 *
 * @return 0 on success, 1 if already initialized.
 */
int m_init ()
{
	m_base_init ();
	if (CS_MAP)
		return 0;

	CS_MAP = m_alloc (100, sizeof (int), 0); /* create list 1 */
	/* system up and running, now some specials */
	CS_ZERO = new_list ("", 1, 1, 1, MFREE_NOALLOC | MFREE_NODESTRUCT);
	m_puti (CS_MAP, CS_ZERO);
	set_free_protection (CS_MAP, MFREE_NODESTRUCT);

	/* FH is created empty by m_base_init(); register default handlers */
	free_fn_t f = NULL;
	m_put (FH, &f);
	f = free_strings_wrap;
	m_put (FH, &f);
	f = free_list_wrap;
	m_put (FH, &f);
	return 0;
}
/**
 * Frees the constant string system.
 * this function does nothing, freeing a constant does not make sense while
 * program is running. instead m_destruct() will free allocated memory for us
 */
void conststr_free (void) { return; }
/**
 * Destroys the MLS library system.
 * Explicitly frees all remaining allocated handles and their contents.
 * Policy: Do not call user registered free_handler functions
 */
void m_destruct ()
{
	MLS_MASTER_LOCK ();
	if (!ML.data)
		ERR ("Not Init.");
	if (CS_MAP)
		((lst_t)lst (&ML, REAL_HDL (CS_MAP)))->free_hdl = 0;
	CS_MAP = 0;
	CS_ZERO = 0;
	MLS_MASTER_UNLOCK ();
	m_base_destruct ();
}
int m_set_data (int m, size_t len, size_t w, const void *data)
{
	if (m <= 0) {
		return new_list (data, len, len, w, MFREE_NOALLOC);
	}
	lst_t lp = lock_handle (m, 1);
	if (!(lp->free_hdl & MFREE_NOALLOC)) {
		ERR ("List %d is not marked MFREE_NOALLOC", m);
	}
	lp->l = len;
	lp->max = len;
	lp->w = w;
	lp->data = (char *)data;
	unlock_handle (lp);
	return m;
}
/**
 * @brief Registers a  a cleanup callback for managed arrays
 * The @p free_fn is triggered automatically when m_free() is called.
 * This allows for custom iteration and deallocation of array elements
 * before the array container itself is removed.
 *
 * @param free_fn The function to be called when freeing handles with this
 * handler ID.
 * @return The handler ID on success, -1 if handler is invalid or too many
 * handlers registered.
 */
int m_reg_freefn (free_fn_t free_fn)
{
	if (m_len (FH) >= MFREE_MASK)
		ERR ("Too many free-fn registered");
	if (!free_fn)
		ERR ("custom free funtion is null");
	return m_put (FH, &free_fn);
}
/**
 * Checks if an MLS handle is valid and hasn't been freed.
 * the purpose of this function is make sure your program
 * does not exit() if you have an invalid handle
 *
 * @param h The handle to check.
 * @return 1 if the handle is valid, 0 if it is not valid.
 */
int m_is_valid (int h) { return !m_is_freed (h); }
/**
 * Checks if an MLS handle is valid and hasn't been freed.
 *
 * @param h The handle to check.
 * @return 1 if the handle is freed or invalid, 0 if it is active.
 */
int m_is_freed (int h)
{
	if (h <= 0)
		return 1;
	/* ponytail: use lock_handle_safe so data+free_hdl are read
	   under the per-handle rwlock, not just the master lock */
	lst_t lp = lock_handle_safe (h, 0);
	if (!lp)
		return 1;
	unlock_handle (lp);
	return 0;
}
/**
 * Returns the free handler ID associated with an MLS handle.
 *
 * @param h The handle.
 * @return The free handler ID.
 */
int m_free_hdl (int h)
{
	if (h <= 0)
		return 0;
	lst_t lp = lock_handle (h, 0);
	int free_hdl = lp->free_hdl;
	unlock_handle (lp);
	return free_hdl;
}
/**
 * Creates a duplicate of an existing m-array.
 * if the original list was write-protected with MFREE_NOALLOC
 * the copy will be read-write. This is not a deep copy operation.
 *
 * @param m The handle of the m-array to duplicate.
 * @return A new handle to the duplicated m-array.
 */
int m_dub (int m)
{
	if (m <= 0)
		return 0;

	lst_t src = lock_handle (m, 0);
	size_t len = src->l;
	size_t width = src->w;
	int free_hdl = src->free_hdl;
	size_t max = len > 0 ? len : 1;

	size_t alloc_size = max * width;
	if (max > 0 && alloc_size / max != width)
		ERR ("Overflow");

	char *data = calloc (max, width);
	if (!data)
		ERR ("Out of Memory");
	if (len > 0)
		memcpy (data, src->data, len * width);
	unlock_handle (src);

	free_hdl &= ~MFREE_NOALLOC;
	return new_list (data, len, max, width, free_hdl);
}
/**
 * Reserves space for n new elements in a handle's list.
 *
 * @param m The handle.
 * @param n The number of elements to reserve.
 * @return The index of the first newly reserved element.
 */
int m_new_safe (int m, size_t n)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	lst_t lp = lock_handle (m, 1);
	int p = lst_new_safe (lp, n);
	unlock_handle (lp);
	return p;
}
int m_new (int m, size_t n)
{
	if (m <= 0)
		return -1;
	int p = m_new_safe (m, n);
	if (p < 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return p;
}
/**
 * Appends one new element to a handle's list and returns a pointer to it.
 *
 * @param m The handle.
 * @return A pointer to the new element.
 */
void *m_add_safe (int m)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return NULL;
	}
	lst_t lp = lock_handle (m, 1);
	int p = lst_new_safe (lp, 1);
	void *ret = p < 0 ? NULL : lst (lp, p);
	unlock_handle (lp);
	return ret;
}
void *m_add (int m)
{
	if (m <= 0)
		return NULL;
	void *ret = m_add_safe (m);
	if (!ret)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return ret;
}
/**
 * Returns the currently allocated capacity (buffer size) of a handle's list.
 *
 * @param m The handle.
 * @return The maximum number of elements before a realloc is needed.
 */
size_t m_bufsize (int m)
{
	if (m <= 0)
		return 0;
	lst_t lp = lock_handle (m, 0);
	size_t max = lp->max;
	unlock_handle (lp);
	return max;
}
/**
 * Reads data from a handle's list into a buffer.
 *
 * @param h The handle.
 * @param p The starting index.
 * @param data Pointer to the destination buffer pointer.
 * @param n The number of elements to read.
 * @return 0 on success.
 */
int m_read (int h, size_t p, void **data, size_t n)
{
	if (h <= 0)
		return -1;
	int ret = m_read_safe (h, p, data, n);
	if (ret != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return ret;
}
/**
 * Non-aborting version of m_read(). Returns -1 on error and sets mls_errno.
 *
 * @param h The handle.
 * @param p The starting index.
 * @param data Pointer to the destination buffer pointer.
 * @param n The number of elements to read.
 * @return 0 on success, -1 on error.
 */
int m_read_safe (int h, size_t p, void **data, size_t n)
{
	if (h <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	if (!data)
		ERR ("Wrong arguments");
	if (p + n < p) {
		mls_errno = MLS_EOVERFLOW;
		return -1;
	}
	lst_t lp = lock_handle (h, 0);
	int ret = lst_read_safe (lp, p, data, n);
	unlock_handle (lp);
	return ret;
}
/**
 * Sets the logical length of a handle's list to zero.
 *
 * @param m The handle.
 */
void m_clear (int m)
{
	if (m <= 0)
		return;
	lst_t lp = lock_handle (m, 1);
	(*lp).l = 0;
	unlock_handle (lp);
}
/**
 * Deletes an element at the specified index from a handle's list.
 * Remaining elements are shifted to close the gap.
 *
 * @param m The handle.
 * @param p The index of the element to delete.
 */
void m_del (int m, size_t p)
{
	if (m <= 0)
		return;
	if (m_del_safe (m, p) != 0)
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
}
/**
 * Non-aborting version of m_del(). Returns -1 on error and sets mls_errno.
 *
 * @param m The handle.
 * @param p The index of the element to delete.
 * @return 0 on success, -1 on error.
 */
int m_del_safe (int m, size_t p)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return -1;
	}
	lst_t lp = lock_handle (m, 1);
	int ret = lst_del_safe (lp, p);
	unlock_handle (lp);
	return ret;
}
/**
 * Removes and returns a pointer to the last element of a handle's list.
 *
 * @param m The handle.
 * @return A pointer to the element, or NULL if the list is empty.
 */
void *m_pop (int m)
{
	if (m <= 0)
		return NULL;
	lst_t lp = lock_handle (m, 1);
	if (lp->l == 0) {
		unlock_handle (lp);
		return NULL;
	}
	lp->l--;
	void *ret = lst (lp, lp->l);
	unlock_handle (lp);
	return ret;
}
/**
 * Inserts n empty (zero-initialized) elements at a specific index in a handle's
 * list.
 *
 * @param m The handle.
 * @param p The insertion index.
 * @param n The number of elements to insert.
 * @return 1 on success, 0 on failure.
 */
int m_ins_safe (int m, size_t p, size_t n)
{
	if (m <= 0) {
		mls_errno = MLS_EINVAL;
		return 0;
	}
	lst_t lp = lock_handle (m, 1);
	int ret = lst_ins_safe (lp, p, n) != NULL;
	unlock_handle (lp);
	return ret;
}
int m_ins (int m, size_t p, size_t n)
{
	if (m <= 0)
		return 0;
	if (!m_ins_safe (m, p, n))
		_mls_die (__LINE__, __FILE__, __FUNCTION__);
	return 1;
}
/**TODO
 * Extracts a sub-range of elements from one list and appends or writes them
 * into another. Supports negative indices (relative to end of list).
 *
 * @param dest The destination handle. If <= 0, a new handle is created.
 * @param offs The offset in the destination list to start writing.
 * @param m The source handle. If <= 0, returns 0 (empty/invalid source;
 *          s_slice() turns that into a new empty string handle).
 * @param a The starting index in the source list.
 * @param b The ending index in the source list (inclusive).
 * @return The destination handle, or 0 if m <= 0.
 */
int m_slice (int dest, int offs, int m, int a, int b)
{
	size_t cnt = 0;
	size_t width = 1;
	char stackbuf[256];
	void *tmp = NULL;

	if (offs < 0)
		ERR ("Invalid slice offset: %d", offs);
	if (m <= 0)
		return 0;

	/* Snapshot bounds + source data under one read lock so a concurrent
	   resize/free cannot invalidate a/cnt before the copy. The temp buffer
	   keeps dest==m overlap-safe. */
	lst_t src_lp = lock_handle (m, 0);
	size_t len = src_lp->l;
	width = src_lp->w;
	if (b < 0)
		b += (int)len;
	if (a < 0)
		a += (int)len;
	if (b >= (int)len)
		b = (int)len - 1;
	if (a >= (int)len)
		a = (int)len - 1;
	if (a < 0)
		a = 0;
	cnt = (b >= a) ? (size_t)(b - a + 1) : 0;
	if (cnt > SIZE_MAX - (size_t)offs) {
		unlock_handle (src_lp);
		ERR ("Integer overflow in slice");
	}
	if (cnt > 0) {
		if (cnt > SIZE_MAX / width) {
			unlock_handle (src_lp);
			ERR ("Integer overflow in slice");
		}
		size_t nbytes = cnt * width;
		/* ponytail: stack buffer avoids malloc for the common short
		   slice; large slices fall back to malloc. */
		if (nbytes <= sizeof (stackbuf)) {
			tmp = stackbuf;
		} else {
			tmp = malloc (nbytes);
			if (!tmp) {
				unlock_handle (src_lp);
				ERR ("Out of Memory");
			}
		}
		memcpy (tmp, (char *)src_lp->data + (size_t)a * width, nbytes);
	}
	unlock_handle (src_lp);

	/* +1 slack for width==1 so s_slice can append its NUL terminator
	   without an immediate realloc. */
	if (dest <= 0)
		dest = m_create (cnt + offs + (width == 1 ? 1 : 0), width);
	lst_t dst_lp = lock_handle (dest, 1);
	if (cnt > 0) {
		dst_lp->l = offs;
		lst_write (dst_lp, offs, tmp, cnt);
	} else {
		if (offs > dst_lp->max &&
		    lst_write_safe (dst_lp, offs, "", 0) != 0)
			_mls_die (__LINE__, __FILE__, __FUNCTION__);
		dst_lp->l = offs;
	}
	unlock_handle (dst_lp);
	if (tmp && tmp != stackbuf)
		free (tmp);
	return dest;
}
/**
 * Removes n elements starting from the specified index from a handle's list.
 * Remaining elements are shifted to close the gap.
 *
 * @param m The handle.
 * @param p The starting index.
 * @param n The number of elements to remove.
 */
void m_remove (int m, size_t p, size_t n)
{
	if (m <= 0)
		return;
	lst_t lp = lock_handle (m, 1);
	lst_remove (lp, p, n);
	unlock_handle (lp);
}
/**
 * Zeroes out the entire data buffer of a handle's list.
 *
 * @param m The handle.
 */
void m_bzero (int m)
{
	lst_t lp = lock_handle (m, 1);
	memset ((*lp).data, 0, (*lp).l * (*lp).w);
	unlock_handle (lp);
}
/**
 * Scans a file until a delimiter character is encountered or EOF is reached.
 * Appends the scanned characters to a handle's list.
 *
 * @param m The handle.
 * @param delim The delimiter character.
 * @param fp The file pointer to read from.
 * @return The delimiter character read, or EOF.
 */
int m_fscan2 (int m, char delim, FILE *fp)
{
	int c;
	m_clear (m);
	while ((c = fgetc (fp)) != EOF) {
		if (c == delim)
			break;
		m_putc (m, c);
	}
	return c;
}
/**
 * Similar to m_fscan2, but returns the length of the data scanned.
 *
 * @param m The handle.
 * @param delim The delimiter character.
 * @param fp The file pointer.
 * @return The number of characters scanned, or EOF if no characters
 * were read before EOF.
 */
int m_fscan (int m, char delim, FILE *fp)
{
	int c = m_fscan2 (m, delim, fp);
	if (c == EOF && m_len (m) == 0)
		return EOF;
	return m_len (m);
}
/**
 * Compares two handle's lists element-by-element using memcmp.
 * only makes sense if width is equal on booth lists
 * @param a The first handle.
 * @param b The second handle.
 * @return <0 if a < b, 0 if a == b, >0 if a > b.
 */
int m_cmp (int a, int b)
{
	if (a == b)
		return 0;
	if (m_width (a) != m_width (b))
		return -1;
	int len_a = m_len (a);
	int len_b = m_len (b);
	int min_len = len_a < len_b ? len_a : len_b;
	int res = memcmp (m_buf (a), m_buf (b), min_len * m_width (a));
	if (res != 0)
		return res;
	return len_a - len_b;
}
/**
 * Looks up a key (represented by a handle) in a list of handles.
 * If not found, the key is appended to the list.
 *
 * @param m The handle of the list to search.
 * @param key The handle to look for.
 * @return The handle found or inserted.
 */
int m_lookup (int m, int key)
{
	int p, *d;
	if (m_len (key) == 0)
		ERR ("Key of zero size");
	m_foreach (m, p, d) if (m_cmp (*d, key) == 0) return *d;
	m_put (m, &key);
	return key;
}
/**
 * Looks up an object of fixed size in a list.
 * If not found, the object is appended.
 *
 * @param m The handle of the list to search.
 * @param obj Pointer to the object to look for.
 * @param size The size of the object in bytes.
 * @return The index of the object.
 */
int m_lookup_obj (int m, void *obj, int size)
{
	int p;
	void *d;
	m_foreach (m, p, d) if (memcmp (d, obj, size) == 0) return p;
	p = m_new (m, 1);
	memcpy (mls (m, p), obj, size);
	return p;
}
/**
 * Looks up a string in a sorted list of strings (char *).
 * If not found and NOT_INSERT is 0, the string is duplicated and inserted in
 * sorted position.
 *
 * The list must be kept sorted: build it via these functions, or call
 * m_qsort(list, cmp_mstr) first. Lookups are then O(log n), not O(n).
 *
 * An empty (or NULL) key counts as "not found": it returns -1 and is never
 * inserted. Empty strings are treated as invalid, so a bad key can never abort
 * the program and needs no special handling by the caller.
 *
 * @param m The handle of the sorted string list.
 * @param key The string to look for.
 * @param NOT_INSERT If non-zero, do not insert the string if not found.
 * @return The index of the string, or -1 if not found (or key is empty).
 */
int m_lookup_str (int m, const char *key, int NOT_INSERT)
{
	int p;
	char *copy;
	if (!key || !*key)
		return -1;
	if (NOT_INSERT)
		return m_bsearch (key, m, cmp_str_elem);
	/* allocate before inserting: no half-filled slot on OOM */
	copy = strdup (key);
	if (!copy)
		return -1;
	p = m_binsert2 (m, key, cmp_str_elem, 0, 0);
	if (p < 0) { /* already present (race): its index */
		free (copy);
		return (-p) - 1;
	}
	*(char **)mls (m, p) = copy;
	return p;
}
/**
 * Looks up a string handle in a sorted list of strings (char *). The key is an
 * mls string handle, so a caller that already holds one need not convert it
 * with m_str(). If not found and NOT_INSERT is 0, the key's text is duplicated
 * and inserted in sorted position.
 *
 * Like m_lookup_str, the list must be kept sorted (O(log n) lookups). An empty
 * key counts as "not found": it returns -1 and is never inserted.
 *
 * @param m The handle of the sorted string list.
 * @param key The string handle to look for.
 * @param NOT_INSERT If non-zero, do not insert the string if not found.
 * @return The index of the string, or -1 if not found (or key is empty).
 */
int m_lookup_mstr (int m, int key, int NOT_INSERT)
{
	const char *s = m_str (key);
	int p;
	char *copy;
	if (!s || !*s)
		return -1;
	if (NOT_INSERT)
		return m_bsearch (s, m, cmp_str_elem);
	/* allocate before inserting: no half-filled slot on OOM */
	copy = strdup (s);
	if (!copy)
		return -1;
	p = m_binsert2 (m, s, cmp_str_elem, 0, 0);
	if (p < 0) { /* already present (race): its index */
		free (copy);
		return (-p) - 1;
	}
	*(char **)mls (m, p) = copy;
	return p;
}
/**
 * Appends a single character to a handle's list.
 *
 * @param m The handle.
 * @param c The character to append.
 * @return The character appended.
 */
int m_putc (int m, char c)
{
	lst_t lp = lock_handle (m, 1);
	int p = lst_new (lp, 1);
	*(char *)lst (lp, p) = c;
	unlock_handle (lp);
	return c;
}
/**
 * Appends a single integer to a handle's list.
 *
 * @param m The handle.
 * @param c The integer to append.
 * @return The integer appended.
 */
int m_puti (int m, int c)
{
	lst_t lp = lock_handle (m, 1);
	int p = lst_new (lp, 1);
	*(int *)lst (lp, p) = c;
	unlock_handle (lp);
	return c;
}
#define UTF8GET()                                                              \
	if (EOS ())                                                            \
		return -1;                                                     \
	c = GETCH ();                                                          \
	INC ();                                                                \
	if ((c & 0x80) == 0)                                                   \
		return c;                                                      \
	if ((c & 0x40) == 0)                                                   \
		return 0xFFFD;                                                 \
	if ((c & 0x20) == 0) {                                                 \
		len = 1;                                                       \
		c &= 0x1F;                                                     \
		goto read;                                                     \
	}                                                                      \
	if ((c & 0x10) == 0) {                                                 \
		len = 2;                                                       \
		c &= 0x0F;                                                     \
		goto read;                                                     \
	}                                                                      \
	if ((c & 0x08) == 0) {                                                 \
		len = 3;                                                       \
		c &= 0x07;                                                     \
		goto read;                                                     \
	}                                                                      \
	if ((c & 0x04) == 0) {                                                 \
		len = 4;                                                       \
		c &= 0x03;                                                     \
		goto read;                                                     \
	}                                                                      \
	if ((c & 0x02) == 0) {                                                 \
		len = 5;                                                       \
		c &= 0x01;                                                     \
		goto read;                                                     \
	}                                                                      \
	return 0xFFFD;                                                         \
	read:                                                                  \
	ret = c;                                                               \
	while (len > 0) {                                                      \
		len--;                                                         \
		if (EOS ())                                                    \
			return -1;                                             \
		c = GETCH ();                                                  \
		if ((c & 0xc0) != 0x80)                                        \
			return 0xFFFD;                                         \
		INC ();                                                        \
		ret = (ret << 6) | (c & 0x3f);                                 \
	}                                                                      \
	return ret
/**
 * Decodes a UTF-8 character from a handle's list starting at index p.
 * Increments p by the number of bytes consumed.
 *
 * @param buf The handle of the buffer.
 * @param p Pointer to the current index.
 * @return The decoded Unicode character point, or -1 on error/EOF.
 */
int m_utf8char (int buf, int *p)
{
	unsigned char c;
	uint32_t ret;
	int len;
#define GETCH() (*(unsigned char *)mls (buf, (*p)))
#define EOS() ((*p) >= m_len (buf))
#define INC() ((*p)++)
	UTF8GET ();
#undef GETCH
#undef EOS
#undef INC
}
/**
 * Decodes a UTF-8 character from a string pointer.
 * Increments the pointer by the number of bytes consumed.
 *
 * @param s Pointer to a string pointer.
 * @return The decoded Unicode character point, or -1 on error/EOF.
 */
int utf8char (char **s)
{
	unsigned char c;
	uint32_t ret;
	int len;
#define GETCH() (**s)
#define EOS() ((**s) == 0)
#define INC() ((*s)++)
	UTF8GET ();
#undef GETCH
#undef EOS
#undef INC
}
/**
 * Reads a single UTF-8 character from a file pointer.
 *
 * @param fp The file pointer.
 * @param buf Buffer to store the UTF-8 byte sequence (null-terminated
 * if len < 6).
 * @return The number of bytes in the UTF-8 character, or EOF.
 */
int utf8_getchar (FILE *fp, utf8_char_t buf)
{
	int len, ch, nx, i;
read_single:
	ch = fgetc (fp);
parse_next_char:
	if (ch < 0x80) {
		len = 1;
		goto read_multi_byte;
	}
	if (ch < 0xC0)
		goto read_single;
	if (ch < 0xE0)
		len = 2;
	else if (ch < 0xF0)
		len = 3;
	else if (ch < 0xF8)
		len = 4;
	else if (ch < 0xFC)
		len = 5;
	else
		len = 6;
read_multi_byte:
	buf[0] = ch;
	for (i = 1; i < len; i++) {
		nx = fgetc (fp);
		if (nx == EOF)
			return EOF;
		if ((nx & 0xC0) != 0x80) {
			ch = nx;
			goto parse_next_char;
		}
		buf[i] = nx;
	}
	return len;
}
/**
 * Comparison function for integers, suitable for qsort or binary
 * search.
 *
 * @param a0 Pointer to first integer.
 * @param b0 Pointer to second integer.
 * @return a0 - b0.
 */
int cmp_int (const void *a0, const void *b0)
{
	return (*(const int *)a0) - (*(const int *)b0);
}
/**
 * Inserts an element into a sorted m-array, maintaining order.
 *
 * @param buf The handle of the m-array.
 * @param data Pointer to the element to insert.
 * @param cmpf Comparison function pointer.
 * @param with_duplicates If non-zero, allows duplicate elements.
 * @return The index where the element was inserted, or -index if it
 * exists and duplicates are not allowed.
 * @bugs if data is not allocated or its alloced size if less the
 * m_width(buf) this will crash!
 */
int m_binsert (int buf, const void *data,
	       int (*cmpf) (const void *data, const void *buf_elem),
	       int with_duplicates)
{
	return m_binsert2 (buf, data, cmpf, with_duplicates, 1);
}
/**
 * Inserts an element into a sorted m-array, maintaining order.
 * Like m_binsert, but with_copy=0 skips copying data into the array —
 * only an empty slot is made room for and the caller must fill it.
 * Use when data is not m_width(buf) bytes long (e.g. a C string looked
 * up in an int list).
 *
 * @param buf The handle of the m-array.
 * @param data Pointer to the element to insert.
 * @param cmpf Comparison function pointer.
 * @param with_duplicates If non-zero, allows duplicate elements.
 * @param with_copy If non-zero, data is copied into the array; if zero,
 *        an empty (zeroed) slot is inserted instead.
 * @return The index where the element was inserted, or -index if it
 * exists and duplicates are not allowed.
 */
int m_binsert2 (int buf, const void *data,
		int (*cmpf) (const void *data, const void *buf_elem),
		int with_duplicates, int with_copy)
{
	int left = 0;
	int right = m_len (buf) + 1;
	int cur = 1;
	void *obj;
	int cmp;
	if (m_len (buf) == 0) {
		if (with_copy)
			m_put (buf, data);
		else
			m_ins (buf, 0, 1);
		return 0;
	}
	while (1) {
		cur = (left + right) / 2;
		obj = mls (buf, cur - 1);
		cmp = cmpf (data, obj);
		if (cmp == 0) {
			if (!with_duplicates)
				return -cur;
			break;
		}
		if (cmp < 0) {
			right = cur;
			if (left + 1 == right)
				break;
		} else {
			left = cur;
			if (left + 1 == right) {
				cur++;
				break;
			}
		}
	}
	cur--;
	m_ins (buf, cur, 1);
	if (with_copy)
		m_write (buf, cur, data, 1);
	return cur;
}
/**
 * Looks up an integer in a sorted list using binary search and inserts
 * it if not found.
 *
 * @param buf The handle of the sorted list.
 * @param key The integer to look for.
 * @param new Optional callback function called when a new element is
 * inserted.
 * @param ctx Context pointer for the callback.
 * @return The index of the integer in the list.
 */
int m_blookup_int (int buf, int key, void (*new) (void *, void *), void *ctx)
{
	void *obj = calloc (1, m_width (buf));
	*(int *)obj = key;
	int p = m_binsert (buf, obj, cmp_int, 0);
	free (obj);
	if (p < 0)
		return (-p) - 1;
	if (new)
		new (mls (buf, p), ctx);
	return p;
}
/**
 * Performs a binary search on a sorted m-array.
 *
 * @param key Pointer to the element to search for.
 * @param list The handle of the sorted m-array.
 * @param compar Comparison function pointer.
 * @return The index of the element if found, or -1.
 */
int m_bsearch (const void *key, int list,
	       int (*compar) (const void *, const void *))
{
	if (list < 1 || m_len (list) == 0)
		return -1;
	void *res = bsearch (key, m_buf (list), m_len (list), m_width (list),
			     compar);
	if (res)
		return (res - m_buf (list)) / m_width (list);
	return -1;
}
/**
 * Similar to m_blookup_int, but returns a pointer to the element.
 *
 * @param buf The handle of the sorted list.
 * @param key The integer to look for.
 * @param new Optional callback function.
 * @param ctx Context pointer.
 * @return A pointer to the element.
 */
void *m_blookup_int_p (int buf, int key, void (*new) (void *, void *),
		       void *ctx)
{
	return mls (buf, m_blookup_int (buf, key, new, ctx));
}
/**
 * Inserts an integer into a sorted list using binary search.
 *
 * @param buf The handle of the sorted list.
 * @param key The integer to insert.
 * @return The index where the integer was inserted or found.
 */
int m_binsert_int (int buf, int key)
{
	return m_blookup_int (buf, key, NULL, NULL);
}
/**
 * Searches for an integer in a sorted list using binary search.
 *
 * @param buf The handle of the sorted list.
 * @param key The integer to search for.
 * @return The index of the integer, or -1 if not found.
 */
int m_bsearch_int (int buf, int key)
{
	extern int m_bsearch (const void *key, int list,
			      int (*compar) (const void *, const void *));
	return m_bsearch (&key, buf, cmp_int);
}
/* Debug implementations (ext part; base wrappers live in mls_base.c) */
#ifdef MLS_DEBUG
/**
 * Internal debug version of m_init.
 * Initializes the master list and the debug ownership list (the latter is
 * created inside m_base_init()).
 *
 * @return 0 on success, 1 if already initialized.
 */
int _m_init ()
{
	if (CS_MAP)
		return 1;
	m_init ();
	return 0;
}

/**
 * Internal debug version of m_destruct.
 * Marks interned constant strings as library-owned, then destroys everything
 * (the base destructor performs the leak check and frees the debug list).
 */
void _m_destruct ()
{
	if (!_mlsdb_active ())
		return;

	/* Interned constant strings are library-owned and deliberately live
	 * until m_destruct(); do not report them as caller leaks. */
	if (CS_MAP) {
		int cp, *cd;
		m_foreach (CS_MAP, cp, cd)
		{
			int ch = REAL_HDL (*cd);
			if (ch > 0)
				_mlsdb_mark_freed (ch);
		}
	}

	m_destruct ();
}

int _m_dub (int ln, const char *fn, const char *fun, int m)
{
	int ret = m_dub (m);
	if (ret > 0 && _mlsdb_active ())
		_debug_create_list (ret, __FUNCTION__, ln, fn, fun);
	return ret;
}

int _m_slice (int ln, const char *fn, const char *fun, int dest, int offs,
	      int m, int a, int b)
{
	int ret = m_slice (dest, offs, m, a, b);
	if (dest <= 0 && ret > 0 && _mlsdb_active ())
		_debug_create_list (ret, __FUNCTION__, ln, fn, fun);
	return ret;
}

/**
 * Internal debug version of m_clear.
 * Records caller information.
 *
 * @param ln Caller line number.
 * @param fn Caller filename.
 * @param fun Caller function name.
 * @param h The handle.
 */
void _m_clear (int ln, const char *fn, const char *fun, int h)
{
	_mlsdb_caller (__FUNCTION__, ln, fn, fun, 1, h, 0, 0);
	m_clear (h);
}

int _s_ccstr (int ln, const char *fn, const char *fun, const char *s)
{
	last_created_hdl = -1;
	int m_uaf = s_ccstr (s);
	if (last_created_hdl != -1) {
		// _debug_create_list(m_uaf, __FUNCTION__, ln, fn, fun
		// );
	}
	return m_uaf;
}

int _s_cstrdup (int ln, const char *fn, const char *fun, const char *s)
{
	last_created_hdl = -1;
	int m_uaf = s_cstrdup (s);
	if (last_created_hdl != -1) {
		_debug_create_list (m_uaf, __FUNCTION__, ln, fn, fun);
	}
	return m_uaf;
}

int _m_wrapstrings (int ln, const char *fn, const char *fun, char **list,
		    int nelem)
{
	int m_uaf = m_wrapstrings (list, nelem);
	// _debug_create_list(m_uaf, __FUNCTION__, ln, fn, fun );
	return m_uaf;
}

int _m_wrapints (int ln, const char *fn, const char *fun, int *list, int nelem)
{
	int m_uaf = m_wrapints (list, nelem);
	// _debug_create_list(m_uaf, __FUNCTION__, ln, fn, fun );
	return m_uaf;
}

int _m_wrapcstr (int ln, const char *fn, const char *fun, char *s)
{
	int m_uaf = m_wrapcstr (s);
	// _debug_create_list(m_uaf, __FUNCTION__, ln, fn, fun );
	return m_uaf;
}

int _m_wrapstrhandles (int ln, const char *fn, const char *fun,
		       const char **list, int nelem)
{
	int m_uaf = m_wrapstrhandles (list, nelem);
	// _debug_create_list(m_uaf, __FUNCTION__, ln, fn, fun );
	return m_uaf;
}
#endif
void conststr_init (void) {}
