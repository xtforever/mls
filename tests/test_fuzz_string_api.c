/* Fuzz the s_* string API with illegal and random parameters.
 *
 * Invariants checked:
 *  - no crash / hang / loud slot error for handle 0, negative handles,
 *    NULL C-strings and out-of-range indices/lengths
 *  - every string-returning function yields a valid handle (>0) that is
 *    NUL-terminated (len==0 or last byte==0)
 *  - clearly illegal parameters yield an *empty* string handle
 *  - array-returning helpers (s_split, s_msplit, s_read_fields) return a
 *    usable container with valid elements
 *
 * FUZZ_ITERS overrides the iteration count, FUZZ_SEED the PRNG seed.
 */
#include "m_extra.h"
#include "m_tool.h"
#include "mls.h"
#include <stdio.h>
#include <stdlib.h>

static uint64_t rng_state;

static uint32_t rnd (void)
{
	uint64_t x = rng_state;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	rng_state = x;
	return (uint32_t)(x >> 32);
}

static int pick (int n) { return (int)(rnd () % (uint32_t)n); }

static void die (const char *fn, int h)
{
	fprintf (stderr, "FAIL %s: returned handle %d\n", fn, h);
	exit (1);
}

/* Returned string handle must be valid and NUL-terminated; frees it. */
static void check_str (int h, const char *fn)
{
	if (h <= 0)
		die (fn, h);
	size_t len = m_len (h);
	if (len > 0) {
		char *p = (char *)m_buf (h);
		if (p[len - 1] != 0) {
			fprintf (stderr,
				 "FAIL %s: result not NUL-terminated "
				 "(len=%zu)\n",
				 fn, len);
			exit (1);
		}
	}
	s_free (h);
}

/* Illegal parameters must produce a valid empty string handle. */
static void check_empty (int h, const char *fn)
{
	if (h <= 0)
		die (fn, h);
	int len = s_strlen (h);
	if (len != 0) {
		fprintf (stderr, "FAIL %s: expected empty, got len %d\n", fn,
			 len);
		exit (1);
	}
	s_free (h);
}

/* String-handle array (s_msplit/s_read_fields): elements must be valid. */
static void check_str_array (int arr, const char *fn, int expect_one_empty)
{
	if (arr <= 0)
		die (fn, arr);
	int i, *d;
	m_foreach (arr, i, d)
	{
		if (*d <= 0)
			die (fn, *d);
		if (s_strlen (*d) < 0)
			die (fn, *d);
	}
	if (expect_one_empty) {
		if (m_len (arr) != 1 || s_strlen (INT (arr, 0)) != 0) {
			fprintf (stderr,
				 "FAIL %s: expected one empty token, len=%zu\n",
				 fn, m_len (arr));
			exit (1);
		}
	}
	m_free (arr);
}

/* char* array (s_split): entries must be non-NULL C-strings. */
static void check_char_array (int arr, const char *fn)
{
	if (arr <= 0)
		die (fn, arr);
	int i;
	char **sp;
	m_foreach (arr, i, sp)
	{
		if (*sp == NULL) {
			fprintf (stderr, "FAIL %s: NULL element\n", fn);
			exit (1);
		}
	}
	m_free (arr);
}

#define NSTR 6
static int g_str[NSTR];
static int g_list; /* MFREE_EACH array owning g_str handles */
static int g_count = NSTR;

static const char *cstrs[] = {NULL, "", "a", "abc", "hello", ",", "123"};
#define NCS (int)(sizeof (cstrs) / sizeof (cstrs[0]))
static const char *pick_cstr (void) { return cstrs[pick (NCS)]; }

/* Random string handle: 0, negative or one of the shared valid handles. */
static int pick_src (void)
{
	switch (pick (6)) {
	case 0:
		return 0;
	case 1:
		return -1;
	case 2:
		return -(int)(rnd () % 100000 + 1);
	default:
		return g_str[pick (g_count)];
	}
}

/* Random string destination: 0, negative or a fresh valid handle.
   The callee returns it; the caller frees the result via check_*. */
static int pick_dest (void)
{
	switch (pick (5)) {
	case 0:
		return 0;
	case 1:
		return -1;
	case 2:
		return -(int)(rnd () % 100000 + 1);
	default:
		return s_dup ("dest");
	}
}

/* Random string-handle array destination: 0, negative or fresh array. */
static int pick_dest_array (void)
{
	switch (pick (4)) {
	case 0:
		return 0;
	case 1:
		return -1;
	default:
		return m_alloc (2, sizeof (int), MFREE_EACH);
	}
}

/* Random char* array destination for s_split. */
static int pick_dest_char_array (void)
{
	switch (pick (4)) {
	case 0:
		return 0;
	case 1:
		return -1;
	default:
		return m_alloc (2, sizeof (char *), MFREE_STR);
	}
}

/* Random srcs argument for s_implode: 0, negative or valid array. */
static int pick_srcs (void)
{
	switch (pick (4)) {
	case 0:
		return 0;
	case 1:
		return -1;
	case 2:
		return -(int)(rnd () % 100000 + 1);
	default:
		return g_list;
	}
}

/* Guaranteed-illegal call into a rotating handle-returning function. */
static void fuzz_invalid (uint32_t k)
{
	int neg = -(int)(rnd () % 100000 + 1);
	int neg2 = -(int)(rnd () % 100000 + 1);
	int h;

	switch (k % 54) {
	case 0:
		h = s_clone (neg);
		check_empty (h, "s_clone");
		break;
	case 1:
		h = s_mdup (neg);
		check_empty (h, "s_mdup");
		break;
	case 2:
		h = s_resize (neg, pick (10));
		check_empty (h, "s_resize(h<0)");
		break;
	case 3:
		h = s_resize (0, neg);
		check_empty (h, "s_resize(len<0)");
		break;
	case 4:
		h = s_app (neg, NULL);
		check_empty (h, "s_app");
		break;
	case 5:
		h = s_app1 (neg, pick_cstr ());
		check_empty (h, "s_app1");
		break;
	case 6:
		h = s_printf (neg, 0, "%d", pick (100));
		check_empty (h, "s_printf(h<0)");
		break;
	case 7:
		h = s_printf (0, 0, NULL);
		check_empty (h, "s_printf(format=NULL)");
		break;
	case 8:
		h = s_cat (neg, pick_cstr ());
		check_empty (h, "s_cat");
		break;
	case 9:
		h = s_mcat (neg, pick_src ());
		check_empty (h, "s_mcat(h<0)");
		break;
	case 10:
		h = s_mcat (0, neg);
		check_empty (h, "s_mcat(src<0)");
		break;
	case 11:
		h = s_ncat (neg, pick_cstr (), pick (5));
		check_empty (h, "s_ncat");
		break;
	case 12:
		h = s_sub (neg, pick (5), pick (5));
		check_empty (h, "s_sub(h<0)");
		break;
	case 13:
		h = s_sub (g_str[0], neg, 1);
		check_empty (h, "s_sub(pos<0)");
		break;
	case 14:
		h = s_left (neg, pick (5));
		check_empty (h, "s_left");
		break;
	case 15:
		h = s_right (neg, pick (5));
		check_empty (h, "s_right");
		break;
	case 16:
		h = s_copy (neg, 0, 1);
		check_empty (h, "s_copy");
		break;
	case 17:
		h = s_slice (neg, 0, g_str[0], 0, 1);
		check_empty (h, "s_slice(dest<0)");
		break;
	case 18:
		h = s_slice (0, 0, neg, 0, 1);
		check_empty (h, "s_slice(m<0)");
		break;
	case 19:
		h = s_slice (0, neg, g_str[0], 0, 1);
		check_empty (h, "s_slice(offs<0)");
		break;
	case 20:
		h = s_replace_c (neg, pick_cstr (), pick_cstr ());
		check_empty (h, "s_replace_c");
		break;
	case 21:
		h = s_trim_c (neg, NULL);
		check_empty (h, "s_trim_c");
		break;
	case 22:
		h = s_trim_left_c (neg, NULL);
		check_empty (h, "s_trim_left_c");
		break;
	case 23:
		h = s_trim_right_c (neg, NULL);
		check_empty (h, "s_trim_right_c");
		break;
	case 24:
		h = s_trim (neg);
		check_empty (h, "s_trim");
		break;
	case 25:
		h = s_lower (neg);
		check_empty (h, "s_lower");
		break;
	case 26:
		h = s_upper (neg);
		check_empty (h, "s_upper");
		break;
	case 27:
		h = s_reverse (neg);
		check_empty (h, "s_reverse");
		break;
	case 28:
		h = s_pad_left (neg, 3, '*');
		check_empty (h, "s_pad_left");
		break;
	case 29:
		h = s_pad_right (neg, 3, '*');
		check_empty (h, "s_pad_right");
		break;
	case 30:
		h = s_base64_decode (neg);
		check_empty (h, "s_base64_decode");
		break;
	case 31:
		h = s_replace (neg, g_str[0], g_str[1], g_str[2], 1);
		check_empty (h, "s_replace(dest<0)");
		break;
	case 32:
		h = s_replace (0, neg, g_str[1], g_str[2], 1);
		check_empty (h, "s_replace(src<0)");
		break;
	case 33:
		h = s_replace (0, g_str[0], neg, g_str[2], 1);
		check_empty (h, "s_replace(pattern<0)");
		break;
	case 34:
		h = s_replace (0, g_str[0], g_str[1], neg, 1);
		check_empty (h, "s_replace(replace<0)");
		break;
	case 35:
		h = s_strcpy_c (neg, pick_cstr ());
		check_empty (h, "s_strcpy_c");
		break;
	case 36:
		h = s_strcpy (neg, g_str[0]);
		check_empty (h, "s_strcpy");
		break;
	case 37:
		h = s_strncpy (neg, g_str[0], 5);
		check_empty (h, "s_strncpy(dst<0)");
		break;
	case 38:
		h = s_strncpy (0, neg, 5);
		check_empty (h, "s_strncpy(src<0)");
		break;
	case 39:
		h = m_strncpy (0, g_str[0], neg);
		check_empty (h, "m_strncpy(max<0)");
		break;
	case 40:
		h = s_implode (neg, g_list, g_str[0]);
		check_empty (h, "s_implode(dest<0)");
		break;
	case 41:
		h = s_implode (0, g_list, neg);
		check_empty (h, "s_implode(sep<0)");
		break;
	case 42:
		h = s_implode (0, neg, g_str[0]);
		check_empty (h, "s_implode(srcs<0)");
		break;
	case 43:
		h = s_implode_q (neg, g_list, g_str[0], '\'');
		check_empty (h, "s_implode_q(dest<0)");
		break;
	case 44:
		h = s_strdup_c (NULL);
		check_empty (h, "s_strdup_c(NULL)");
		break;
	case 45:
		h = s_app1 (0, NULL);
		check_empty (h, "s_app1(0,NULL)");
		break;
	case 46:
		h = s_strcpy_c (0, NULL);
		check_empty (h, "s_strcpy_c(0,NULL)");
		break;
	case 47:
		h = s_join (NULL, NULL);
		check_empty (h, "s_join(NULL)");
		break;
	case 48:
		h = s_sub (g_str[0], 0, 0);
		check_empty (h, "s_sub(len=0)");
		break;
	case 49:
		h = s_left (g_str[0], 0);
		check_empty (h, "s_left(n=0)");
		break;
	case 50:
		h = s_strncpy (0, g_str[0], 0);
		check_empty (h, "s_strncpy(max=0)");
		break;
	case 51:
		h = s_implode_q (0, neg2, neg, 0);
		check_empty (h, "s_implode_q(invalid)");
		break;
	case 52:
		h = s_pad_left (0, 0, '*');
		check_empty (h, "s_pad_left(0,0)");
		break;
	default:
		h = s_pad_right (0, 0, '*');
		check_empty (h, "s_pad_right(0,0)");
		break;
	}
}

static void fuzz_iteration (void)
{
	int a = pick_src ();
	int b = pick_src ();
	const char *cs = pick_cstr ();
	int off = (int)(rnd () % 7) - 2;  /* -2..4 */
	int idx = (int)(rnd () % 13) - 6; /* -6..6 */
	int h;

	/* Read-only API: never crash, regardless of parameters. */
	(void)s_strlen (a);
	(void)s_isempty (a);
	(void)s_cmp (a, b);
	(void)s_ncmp (a, b, off);
	(void)s_subcmp (a, idx, off, b, idx, off);
	(void)s_strncmp (a, off, b, off);
	(void)s_strncmp2 (a, off, b, idx, off);
	(void)s_strncmpr (a, b);
	(void)s_casecmp (a, b);
	(void)s_ncasecmp (a, b, off);
	(void)s_has_prefix (a, cs);
	(void)s_has_suffix (a, cs);
	(void)s_chr (a, (int)(rnd () % 256), off);
	(void)s_rchr (a, (int)(rnd () % 256));
	(void)s_find (a, cs);
	(void)s_spn (a, cs);
	(void)s_cspn (a, cs);
	(void)s_strstr (a, off, b);
	(void)s_hash (a);
	(void)s_lastchar (a);
	(void)s_index (a, off, (int)(rnd () % 256));
	(void)s_strcmp_c (a, cs);
	(void)s_to_long (a);
	(void)s_is_numeric (a);
	(void)s_is_alpha (a);
	(void)s_secure_cmp (a, b);

	/* Functions returning a new string handle (shared sources). */
	h = s_clone (pick_src ());
	check_str (h, "s_clone");
	h = s_mdup (pick_src ());
	check_str (h, "s_mdup");
	h = s_dup (pick_cstr ());
	check_str (h, "s_dup");
	h = s_strdup_c (pick_cstr ());
	check_str (h, "s_strdup_c");
	h = s_sub (pick_src (), idx, off);
	check_str (h, "s_sub");
	h = s_left (pick_src (), off);
	check_str (h, "s_left");
	h = s_right (pick_src (), off);
	check_str (h, "s_right");
	h = s_copy (pick_src (), idx, off);
	check_str (h, "s_copy");
	h = s_slice (pick_dest (), pick (2) ? pick (5) : -1, pick_src (), idx,
		     off);
	check_str (h, "s_slice");
	h = s_replace_c (pick_src (), pick_cstr (), pick_cstr ());
	check_str (h, "s_replace_c");
	h = s_trim_c (pick_src (), pick_cstr ());
	check_str (h, "s_trim_c");
	h = s_trim_left_c (pick_src (), pick_cstr ());
	check_str (h, "s_trim_left_c");
	h = s_trim_right_c (pick_src (), pick_cstr ());
	check_str (h, "s_trim_right_c");
	h = s_pad_left (pick_src (), (int)(rnd () % 7) - 2,
			(char)('a' + pick (5)));
	check_str (h, "s_pad_left");
	h = s_pad_right (pick_src (), (int)(rnd () % 7) - 2,
			 (char)('a' + pick (5)));
	check_str (h, "s_pad_right");
	h = s_base64_decode (pick_src ());
	check_str (h, "s_base64_decode");
	if (pick (2))
		h = s_join (pick_cstr (), "x", NULL);
	else
		h = s_join (pick_cstr (), NULL);
	check_str (h, "s_join");
	h = s_from_long ((long)rnd ());
	check_str (h, "s_from_long");
	h = s_from_int ((int)rnd ());
	check_str (h, "s_from_int");
	h = s_from_double ((double)pick (100) / 3.0);
	check_str (h, "s_from_double");
	h = s_strncpy (pick_dest (), pick_src (), idx);
	check_str (h, "s_strncpy");
	h = m_strncpy (pick_dest (), pick_src (), idx);
	check_str (h, "m_strncpy");

	/* In-place / destination-based string functions (fresh dest handles).
	 */
	h = s_resize (pick_dest (), idx);
	check_str (h, "s_resize");
	h = s_trim (pick_dest ());
	check_str (h, "s_trim");
	h = s_lower (pick_dest ());
	check_str (h, "s_lower");
	h = s_upper (pick_dest ());
	check_str (h, "s_upper");
	h = s_reverse (pick_dest ());
	check_str (h, "s_reverse");
	int d = pick_dest ();
	s_clear (d);
	if (d > 0)
		s_free (d);
	h = s_app (pick_dest (), pick_cstr (), NULL);
	check_str (h, "s_app");
	h = s_app1 (pick_dest (), (char *)pick_cstr ());
	check_str (h, "s_app1");
	h = s_cat (pick_dest (), pick_cstr ());
	check_str (h, "s_cat");
	h = s_mcat (pick_dest (), pick_src ());
	check_str (h, "s_mcat");
	h = s_ncat (pick_dest (), pick_cstr (), off);
	check_str (h, "s_ncat");
	h = s_printf (pick_dest (), pick (2) ? -1 : 0, pick (2) ? "%d" : NULL,
		      pick (100));
	check_str (h, "s_printf");
	h = s_strcpy_c (pick_dest (), pick_cstr ());
	check_str (h, "s_strcpy_c");
	h = s_strcpy (pick_dest (), pick_src ());
	check_str (h, "s_strcpy");
	h = s_replace (pick_dest (), pick_src (), pick_src (), pick_src (),
		       off);
	check_str (h, "s_replace");
	h = s_implode (pick_dest (), pick_srcs (), pick_src ());
	check_str (h, "s_implode");
	h = s_implode_q (pick_dest (), pick_srcs (), pick_src (),
			 pick (2) ? '\'' : 0);
	check_str (h, "s_implode_q");

	/* Array-returning helpers. */
	int src = pick_src ();
	int pat = pick_src ();
	int arr = s_msplit (pick_dest_array (), src, pat);
	check_str_array (arr, "s_msplit",
			 src <= 0 || pat <= 0 || s_isempty (pat));
	arr = s_msplit_trim (pick_dest_array (), pick_src (), pick_src (),
			     pick (2));
	check_str_array (arr, "s_msplit_trim", 0);
	int sl = s_split (pick_dest_char_array (), pick_cstr (),
			  (int)(rnd () % 128), pick (2));
	check_char_array (sl, "s_split");
	int rf = s_read_fields (pick_dest_array (), NULL, pick_cstr (),
				pick (2));
	check_str_array (rf, "s_read_fields", 0);

	/* Invalid-only paths without a handle result. */
	(void)s_readln (pick (2) ? 0 : -1, NULL);
	(void)s_regex (0, NULL, a);
	(void)s_regex (0, "a", -1);
	(void)s_free (0); /* debug wrapper warns on negative handles */
}

int main (void)
{
	long iters = 3000;
	const char *env = getenv ("FUZZ_ITERS");
	if (env && atol (env) > 0)
		iters = atol (env);
	env = getenv ("FUZZ_SEED");
	rng_state =
		env ? (uint64_t)strtoull (env, NULL, 0) : 0x9e3779b97f4a7c15ULL;
	if (rng_state == 0)
		rng_state = 1;

	m_init ();
	conststr_init ();
	g_str[0] = s_dup ("hello");
	g_str[1] = s_dup ("");
	g_str[2] = s_dup ("a,b,c");
	g_str[3] = s_dup ("123");
	g_str[4] = s_dup ("l");
	g_str[5] = s_dup ("L");
	g_list = m_alloc (NSTR, sizeof (int), MFREE_EACH);
	for (int i = 0; i < NSTR; i++)
		m_put (g_list, &g_str[i]);

	for (long i = 0; i < iters; i++) {
		fuzz_invalid ((uint32_t)i);
		fuzz_iteration ();
	}

	/* g_list owns the g_str handles via MFREE_EACH. */
	m_free (g_list);
	conststr_free ();
	m_destruct ();
	printf ("string api fuzz: %ld iterations OK\n", iters);
	return 0;
}
