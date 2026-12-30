#include "m_extra.h"
#include "m_tool.h"
#include "mls.h"
#include <setjmp.h>
#include <signal.h>

#undef ASSERT
#include "greatest.h"

#define ASSERT_EMPTY_HANDLE(expr)                                              \
	do {                                                                   \
		int _h = (expr);                                               \
		ASSERT (_h > 0);                                               \
		ASSERT_EQ (0, s_strlen (_h));                                  \
		s_free (_h);                                                   \
	} while (0)

#define ASSERT_ERR(expr, expected)                                             \
	do {                                                                   \
		mls_errno = MLS_OK;                                            \
		long long _v = (long long)(expr);                              \
		ASSERT_EQ ((long long)(expected), _v);                         \
		ASSERT_EQ (MLS_EINVAL, mls_errno);                             \
	} while (0)

SUITE (string_robustness_suite);

/* Edge Case: Handle 0 */
TEST test_handle_zero (void)
{
	/* Handle 0 means the empty string. */
	ASSERT_EQ (0, s_strlen (0));
	ASSERT_EQ (1, s_isempty (0));
	ASSERT_EQ (0, s_cmp (0, 0));
	ASSERT_EQ (1, s_has_prefix (0, ""));
	ASSERT_EQ (1, s_has_suffix (0, ""));
	ASSERT_EQ (0, s_has_prefix (0, "a"));
	ASSERT_EQ (0, s_has_suffix (0, "a"));
	ASSERT_EQ (-1, s_find (0, "x"));
	ASSERT_EQ (-1, s_chr (0, 'x', 0));

	int empty = s_dup ("");
	ASSERT_EQ (0, s_cmp (0, empty));
	ASSERT_EQ (0, s_cmp (empty, 0));
	ASSERT_EQ (0, s_casecmp (0, empty));
	ASSERT_EQ (0, s_secure_cmp (0, 0));
	ASSERT_EQ (0, s_secure_cmp (0, empty));
	int one = s_dup ("a");
	ASSERT (s_cmp (0, one) < 0);
	ASSERT_EQ (1, s_secure_cmp (0, one));
	s_free (empty);
	s_free (one);

	/* Mutating/creating functions allocate on 0 and return the handle. */
	int h = s_clone (0);
	ASSERT (h > 0);
	ASSERT_EQ (0, s_strlen (h));
	s_free (h);

	h = s_app (0, "a", NULL);
	ASSERT_EQ (1, s_strlen (h));
	ASSERT_STR_EQ ("a", m_str (h));
	s_free (h);

	h = s_app1 (0, "b");
	ASSERT_STR_EQ ("b", m_str (h));
	s_free (h);

	h = s_cat (0, "c");
	ASSERT_STR_EQ ("c", m_str (h));
	s_free (h);

	h = s_sub (0, 0, 10);
	ASSERT (h > 0);
	ASSERT_EQ (0, s_strlen (h));
	s_free (h);

	h = s_trim (0);
	ASSERT (h > 0 && s_strlen (h) == 0);
	s_free (h);
	h = s_lower (0);
	ASSERT (h > 0 && s_strlen (h) == 0);
	s_free (h);
	h = s_upper (0);
	ASSERT (h > 0 && s_strlen (h) == 0);
	s_free (h);
	h = s_reverse (0);
	ASSERT (h > 0 && s_strlen (h) == 0);
	s_free (h);
	h = s_replace_c (0, "a", "b");
	ASSERT (h > 0 && s_strlen (h) == 0);
	s_free (h);
	h = s_resize (0, 3);
	ASSERT (h > 0 && m_len (h) == 4);
	s_free (h);

	h = s_slice (0, 0, 0, 0, -1);
	ASSERT (h > 0 && s_strlen (h) == 0);
	s_free (h);
	int dest = s_dup ("xxx");
	ASSERT_EQ (dest, s_slice (dest, 0, 0, 0, -1));
	ASSERT_EQ (0, s_strlen (dest));
	s_free (dest);

	/* Separator 0 means empty separator. */
	int list = m_alloc (2, sizeof (int), MFREE_EACH);
	int a = s_dup ("a");
	int b = s_dup ("b");
	m_put (list, &a);
	m_put (list, &b);
	int joined = s_implode (0, list, 0);
	ASSERT_STR_EQ ("ab", m_str (joined));
	s_free (joined);
	m_free (list);

	/* Negative handles stay errors: read-only return error values,
	   handle-returning functions return a valid empty string handle. */
	mls_errno = MLS_OK;
	ASSERT_EQ (0, s_strlen (-1));
	ASSERT_EQ (MLS_EINVAL, mls_errno);
	mls_errno = MLS_OK;
	ASSERT_EQ (0, s_has_prefix (-1, ""));
	ASSERT_EQ (MLS_EINVAL, mls_errno);
	mls_errno = MLS_OK;
	h = s_clone (-1);
	ASSERT (h > 0 && s_strlen (h) == 0);
	ASSERT_EQ (MLS_EINVAL, mls_errno);
	s_free (h);
	mls_errno = MLS_OK;
	h = s_trim (-1);
	ASSERT (h > 0 && s_strlen (h) == 0);
	ASSERT_EQ (MLS_EINVAL, mls_errno);
	s_free (h);

	h = s_dup (NULL);
	ASSERT (h > 0);
	ASSERT_EQ (0, s_strlen (h));
	s_free (h);

	PASS ();
}
#include <sys/wait.h>
#include <unistd.h>

/* Helper to check if a function calls exit(1) */
static int check_if_exit (void (*fn) (int), int arg)
{
	pid_t pid = fork ();
	if (pid == 0) {
		/* child */
		fn (arg);
		exit (0); /* should not reach here if fn calls ERR */
	}
	int status;
	waitpid (pid, &status, 0);
	return WIFEXITED (status) && WEXITSTATUS (status) == 1;
}

static void call_m_str (int h) { m_str (h); }

/* Edge Case: Not Null-Terminated Strings */
TEST test_non_terminated (void)
{
	/* Create a buffer manually that is NOT null-terminated */
	int h = m_alloc (5, 1, MFREE);
	m_setlen (h, 5);
	memcpy (m_buf (h), "ABCDE", 5);

	/* m_str(h) should now trigger ERR and exit(1) because of the new check
	 */
	ASSERT (check_if_exit (call_m_str, h));

	/* s_clone should fix termination */
	int c = s_clone (h);
	ASSERT_EQ (5, s_strlen (c));
	ASSERT_EQ (0, CHAR (c, 5));
	ASSERT_STR_EQ ("ABCDE", m_str (c));

	/* s_sub should fix termination */
	int sub = s_sub (h, 1, 3); /* "BCD" */
	ASSERT_EQ (3, s_strlen (sub));
	ASSERT_EQ (0, CHAR (sub, 3));
	ASSERT_STR_EQ ("BCD", m_str (sub));

	s_free (h);
	s_free (c);
	s_free (sub);
	PASS ();
}

/* Edge Case: Freed Handles */
/* Note: Accessing a freed handle via mls() or m_buf() triggers ERR and exits.
   We can only safely check them with m_is_freed().
   Testing if s_functions crash on freed handles is hard without fork/wait
   because the library calls exit(1).
*/
TEST test_freed_handle (void)
{
	int h = s_dup ("Freed");
	s_free (h);
	ASSERT (m_is_freed (h));

	/* We don't call s_strlen(h) here because it would trigger exit(1)
	   inside get_list() in debug mode.
	   A robust application should check m_is_freed() before passing
	   untrusted handles.
	*/
	PASS ();
}

/* Edge Case: Very large slices and negative indices */
TEST test_slice_extremes (void)
{
	int h = s_dup ("Robustness");

	/* b < a should return empty */
	int s = s_slice (0, 0, h, 5, 2);
	ASSERT_EQ (0, s_strlen (s));
	s_free (s);

	/* b far out of bounds */
	s = s_slice (0, 0, h, 0, 1000);
	ASSERT_STR_EQ ("Robustness", m_str (s));
	s_free (s);

	/* a out of bounds */
	s = s_slice (0, 0, h, 50, 60);
	ASSERT_EQ (0, s_strlen (s));
	s_free (s);

	s_free (h);
	PASS ();
}

/* Edge Case: s_replace with non-terminated sources */
TEST test_replace_robustness (void)
{
	int src = m_alloc (10, 1, MFREE);
	m_setlen (src, 10);
	memcpy (m_buf (src), "A B A B A ", 10); /* No null terminator */

	int pat = s_dup ("A");
	int rep = s_dup ("XXX");

	int res = s_replace (0, src, pat, rep, -1);
	ASSERT (res > 0);
	ASSERT_EQ (0, CHAR (res, m_len (res) - 1)); /* Ensure null terminated */
	ASSERT (s_strlen (res) > 10);

	s_free (src);
	s_free (pat);
	s_free (rep);
	s_free (res);
	PASS ();
}

/* Edge Case: Multiple Null Bytes at the end */
TEST test_multiple_nulls (void)
{
	int h = s_dup ("Hello");
	m_putc (h, 0);
	m_putc (h, 0);
	m_putc (h, 0);

	/* Original string "Hello" (5) + 4 null bytes = 9 total len */
	ASSERT_EQ (9, m_len (h));
	ASSERT_EQ (5, s_strlen (h));

	s_free (h);
	PASS ();
}

/* Test for s_subcmp */
TEST test_s_subcmp (void)
{
	int s0 = s_dup ("Hello World");
	int s1 = s_dup ("Gems Hello World");

	/* Compare "Hello" in both */
	ASSERT_EQ (0, s_subcmp (s0, 0, 4, s1, 5, 9));

	/* Compare "World" in both */
	ASSERT_EQ (0, s_subcmp (s0, 6, 10, s1, 11, 15));

	/* Compare "Hello" vs "World" */
	ASSERT (s_subcmp (s0, 0, 4, s0, 6, 10) < 0);

	/* Handle 0 cases */
	ASSERT_EQ (0, s_subcmp (0, 0, 0, 0, 0, 0));
	ASSERT (s_subcmp (0, 0, 0, s0, 0, 0) < 0);

	/* Negative indices */
	ASSERT_EQ (0, s_subcmp (s0, 0, 4, s1, 5, -7));

	s_free (s0);
	s_free (s1);
	PASS ();
}

/* Every handle-returning string function must return a valid empty handle
   when given handle 0 (NULL) or otherwise empty input. */
TEST test_all_zero_handles_are_empty (void)
{
	ASSERT_EMPTY_HANDLE (s_dup (NULL));
	ASSERT_EMPTY_HANDLE (s_clone (0));
	ASSERT_EMPTY_HANDLE (s_mdup (0));
	ASSERT_EMPTY_HANDLE (s_resize (0, 0));
	ASSERT_EMPTY_HANDLE (s_app (0, NULL));
	ASSERT_EMPTY_HANDLE (s_app1 (0, NULL));
	ASSERT_EMPTY_HANDLE (s_printf (0, 0, "%s", ""));
	ASSERT_EMPTY_HANDLE (s_printf (0, 0, NULL));
	ASSERT_EMPTY_HANDLE (s_cat (0, NULL));
	ASSERT_EMPTY_HANDLE (s_mcat (0, 0));
	ASSERT_EMPTY_HANDLE (s_ncat (0, NULL, 5));
	ASSERT_EMPTY_HANDLE (s_ncat (0, "x", 0));
	ASSERT_EMPTY_HANDLE (s_sub (0, 0, 5));
	ASSERT_EMPTY_HANDLE (s_left (0, 5));
	ASSERT_EMPTY_HANDLE (s_right (0, 5));
	ASSERT_EMPTY_HANDLE (s_copy (0, 0, -1));
	ASSERT_EMPTY_HANDLE (s_slice (0, 0, 0, 0, -1));
	ASSERT_EMPTY_HANDLE (s_replace_c (0, "a", "b"));
	ASSERT_EMPTY_HANDLE (s_replace_c (0, NULL, NULL));
	ASSERT_EMPTY_HANDLE (s_trim_c (0, NULL));
	ASSERT_EMPTY_HANDLE (s_trim_left_c (0, NULL));
	ASSERT_EMPTY_HANDLE (s_trim_right_c (0, NULL));
	ASSERT_EMPTY_HANDLE (s_trim (0));
	ASSERT_EMPTY_HANDLE (s_lower (0));
	ASSERT_EMPTY_HANDLE (s_upper (0));
	ASSERT_EMPTY_HANDLE (s_reverse (0));
	ASSERT_EMPTY_HANDLE (s_pad_left (0, 0, '*'));
	ASSERT_EMPTY_HANDLE (s_pad_right (0, 0, '*'));
	ASSERT_EMPTY_HANDLE (s_base64_decode (0));
	ASSERT_EMPTY_HANDLE (s_replace (0, 0, 0, 0, -1));
	ASSERT_EMPTY_HANDLE (s_replace (0, 0, 0, 0, 1));
	ASSERT_EMPTY_HANDLE (s_strcpy_c (0, NULL));
	ASSERT_EMPTY_HANDLE (s_strcpy (0, 0));
	ASSERT_EMPTY_HANDLE (s_strncpy (0, 0, 5));
	ASSERT_EMPTY_HANDLE (m_strncpy (0, 0, 5));
	ASSERT_EMPTY_HANDLE (s_implode (0, 0, 0));
	ASSERT_EMPTY_HANDLE (s_implode_q (0, 0, 0, 0));
	ASSERT_EMPTY_HANDLE (s_strdup_c (NULL));
	ASSERT_EMPTY_HANDLE (s_join (NULL, NULL));

	/* Array-returning split/read helpers: no crash, empty token/list. */
	int pat = s_dup (",");
	int arr = s_msplit (0, 0, pat);
	ASSERT (arr > 0);
	ASSERT_EQ (1, (int)m_len (arr));
	ASSERT_EQ (0, s_strlen (INT (arr, 0)));
	m_free (arr);

	arr = s_msplit (0, 0, 0);
	ASSERT (arr > 0 && m_len (arr) == 1);
	ASSERT_EQ (0, s_strlen (INT (arr, 0)));
	m_free (arr);

	int src = s_dup ("abc");
	int empty_pat = s_dup ("");
	arr = s_msplit (0, src, empty_pat);
	ASSERT (arr > 0 && m_len (arr) == 1);
	ASSERT_EQ (0, s_strlen (INT (arr, 0)));
	m_free (arr);
	arr = s_msplit_trim (0, src, empty_pat, 1);
	ASSERT (arr > 0 && m_len (arr) == 1);
	ASSERT_EQ (0, s_strlen (INT (arr, 0)));
	m_free (arr);
	s_free (src);
	s_free (empty_pat);
	s_free (pat);

	int sl = s_split (0, NULL, ',', 0);
	ASSERT (sl > 0 && m_len (sl) == 1);
	ASSERT_STR_EQ ("", STR (sl, 0));
	m_free (sl);

	int rf = s_read_fields (0, NULL, NULL, 0);
	ASSERT (rf > 0 && m_len (rf) == 0);
	m_free (rf);

	PASS ();
}

/* Invalid parameters (negative handles, bad indices/limits) must not return
   0, crash or hang: handle-returning functions return an empty string. */
TEST test_invalid_params_return_empty (void)
{
	int src = s_dup ("hello");
	int pat = s_dup ("l");
	int rep = s_dup ("L");
	int list = m_alloc (2, sizeof (int), MFREE_EACH);
	int el = s_dup ("x");
	m_put (list, &el);

	ASSERT_EMPTY_HANDLE (s_clone (-1));
	ASSERT_EMPTY_HANDLE (s_mdup (-1));
	ASSERT_EMPTY_HANDLE (s_resize (-1, 0));
	ASSERT_EMPTY_HANDLE (s_resize (0, -1));
	ASSERT_EMPTY_HANDLE (s_app (-1, NULL));
	ASSERT_EMPTY_HANDLE (s_app1 (-1, "x"));
	ASSERT_EMPTY_HANDLE (s_printf (-1, 0, "x"));
	ASSERT_EMPTY_HANDLE (s_cat (-1, "x"));
	ASSERT_EMPTY_HANDLE (s_mcat (-1, 0));
	ASSERT_EMPTY_HANDLE (s_mcat (0, -1));
	ASSERT_EMPTY_HANDLE (s_ncat (-1, "x", 1));
	ASSERT_EMPTY_HANDLE (s_sub (-1, 0, 1));
	ASSERT_EMPTY_HANDLE (s_sub (src, -1, 1));
	ASSERT_EMPTY_HANDLE (s_sub (src, 0, 0));
	ASSERT_EMPTY_HANDLE (s_left (-1, 1));
	ASSERT_EMPTY_HANDLE (s_left (src, 0));
	ASSERT_EMPTY_HANDLE (s_right (-1, 1));
	ASSERT_EMPTY_HANDLE (s_right (src, 0));
	ASSERT_EMPTY_HANDLE (s_copy (-1, 0, 1));
	ASSERT_EMPTY_HANDLE (s_copy (src, 5, 2));
	ASSERT_EMPTY_HANDLE (s_slice (-1, 0, src, 0, 1));
	ASSERT_EMPTY_HANDLE (s_slice (0, 0, -1, 0, 1));
	ASSERT_EMPTY_HANDLE (s_slice (0, -1, src, 0, 1));
	ASSERT_EMPTY_HANDLE (s_slice (0, 0, src, 50, 60));
	ASSERT_EMPTY_HANDLE (s_replace_c (-1, "a", "b"));
	ASSERT_EMPTY_HANDLE (s_trim_c (-1, NULL));
	ASSERT_EMPTY_HANDLE (s_trim_left_c (-1, NULL));
	ASSERT_EMPTY_HANDLE (s_trim_right_c (-1, NULL));
	ASSERT_EMPTY_HANDLE (s_trim (-1));
	ASSERT_EMPTY_HANDLE (s_lower (-1));
	ASSERT_EMPTY_HANDLE (s_upper (-1));
	ASSERT_EMPTY_HANDLE (s_reverse (-1));
	ASSERT_EMPTY_HANDLE (s_pad_left (-1, 3, '*'));
	ASSERT_EMPTY_HANDLE (s_pad_right (-1, 3, '*'));
	ASSERT_EMPTY_HANDLE (s_base64_decode (-1));
	ASSERT_EMPTY_HANDLE (s_replace (-1, src, pat, rep, 1));
	ASSERT_EMPTY_HANDLE (s_replace (0, -1, pat, rep, 1));
	ASSERT_EMPTY_HANDLE (s_replace (0, src, -1, rep, 1));
	ASSERT_EMPTY_HANDLE (s_replace (0, src, pat, -1, 1));
	ASSERT_EMPTY_HANDLE (s_strcpy_c (-1, "x"));
	ASSERT_EMPTY_HANDLE (s_strcpy (-1, src));
	ASSERT_EMPTY_HANDLE (s_strcpy (0, -1));
	ASSERT_EMPTY_HANDLE (s_strncpy (-1, src, 5));
	ASSERT_EMPTY_HANDLE (s_strncpy (0, -1, 5));
	ASSERT_EMPTY_HANDLE (s_strncpy (0, src, 0));
	ASSERT_EMPTY_HANDLE (s_strncpy (0, src, -1));
	ASSERT_EMPTY_HANDLE (m_strncpy (0, src, 0));
	ASSERT_EMPTY_HANDLE (s_implode (-1, list, 0));
	ASSERT_EMPTY_HANDLE (s_implode (0, -1, 0));
	ASSERT_EMPTY_HANDLE (s_implode (0, list, -1));
	ASSERT_EMPTY_HANDLE (s_implode_q (-1, list, 0, 0));
	ASSERT_EMPTY_HANDLE (s_implode_q (0, -1, 0, 0));
	ASSERT_EMPTY_HANDLE (s_implode_q (0, list, -1, 0));

	/* Valid dest is reused and cleared on invalid parameters. */
	int d = s_dup ("xxx");
	ASSERT_EQ (d, s_resize (d, -1));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_STR_EQ ("xxx", m_str (d));
	ASSERT_EQ (d, s_mcat (d, -1));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_EQ (d, s_slice (d, 0, -1, 0, 1));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_EQ (d, s_slice (d, -1, src, 0, 1));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_EQ (d, s_replace (d, -1, pat, rep, 1));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_EQ (d, s_strncpy (d, src, 0));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_EQ (d, s_implode (d, -1, 0));
	ASSERT_EQ (0, s_strlen (d));
	d = s_strcpy_c (d, "xxx");
	ASSERT_EQ (d, s_strcpy_c (d, NULL));
	ASSERT_EQ (0, s_strlen (d));
	s_free (d);

	/* Array-returning helpers with negative dest/handles. */
	int arr = s_msplit (-1, src, pat);
	ASSERT (arr > 0 && m_len (arr) == 1);
	ASSERT_EQ (0, s_strlen (INT (arr, 0)));
	m_free (arr);
	arr = s_msplit_trim (-1, src, pat, 1);
	ASSERT (arr > 0 && m_len (arr) == 1);
	ASSERT_EQ (0, s_strlen (INT (arr, 0)));
	m_free (arr);
	int sl = s_split (-1, NULL, ',', 0);
	ASSERT (sl > 0 && m_len (sl) == 1);
	ASSERT_STR_EQ ("", STR (sl, 0));
	m_free (sl);
	int rf = s_read_fields (-1, NULL, NULL, 0);
	ASSERT (rf > 0 && m_len (rf) == 0);
	m_free (rf);

	/* Valid corner cases that must keep working. */
	int sub = s_sub (src, 0, -1);
	ASSERT_STR_EQ ("hello", m_str (sub));
	s_free (sub);

	s_free (src);
	s_free (pat);
	s_free (rep);
	m_free (list);
	PASS ();
}

/* Read-only string functions with 0 (empty string) and negative errors. */
TEST test_readonly_zero_and_negative (void)
{
	int empty = s_dup ("");
	int one = s_dup ("a");

	ASSERT_EQ (0, s_ncmp (0, empty, 5));
	ASSERT_EQ (0, s_strncmp (0, 0, empty, 5));
	ASSERT_EQ (0, s_strncmp2 (0, 0, 0, 0, 5));
	ASSERT_EQ (0, s_strncmpr (0, empty));
	ASSERT_EQ (0, s_strncmpr (0, 0));
	ASSERT_EQ (-1, s_rchr (0, 'a'));
	ASSERT_EQ (-1, s_strstr (0, 0, 0));
	ASSERT_EQ (-1, s_strstr (0, 0, empty));
	ASSERT_EQ (-1, s_strstr (empty, 0, one));
	ASSERT_EQ (0, s_spn (0, "a"));
	ASSERT_EQ (0, s_cspn (0, "a"));
	ASSERT_EQ (s_hash (0), s_hash (empty));
	ASSERT_EQ (0, s_lastchar (0));
	ASSERT_EQ (-1, s_index (0, 0, 'a'));
	ASSERT_EQ (0, s_ncasecmp (0, empty, 5));
	ASSERT_EQ (0, s_strcmp_c (0, ""));
	ASSERT (s_strcmp_c (0, "a") < 0);
	ASSERT_EQ (0L, s_to_long (0));
	ASSERT_EQ (0, s_is_numeric (0));
	ASSERT_EQ (0, s_is_alpha (0));
	ASSERT_EQ (0, s_subcmp (0, 0, -1, empty, 0, -1));

	ASSERT_ERR (s_strlen (-1), 0);
	ASSERT_ERR (s_cmp (-1, 0), 0);
	ASSERT_ERR (s_ncmp (-1, 0, 5), 0);
	ASSERT_ERR (s_subcmp (-1, 0, -1, 0, 0, -1), 0);
	ASSERT_ERR (s_strncmp (-1, 0, 0, 5), 0);
	ASSERT_ERR (s_strncmp2 (-1, 0, 0, 0, 5), 0);
	ASSERT_ERR (s_strncmpr (-1, 0), 0);
	ASSERT_ERR (s_casecmp (-1, 0), 0);
	ASSERT_ERR (s_ncasecmp (-1, 0, 5), 0);
	ASSERT_ERR (s_has_prefix (-1, ""), 0);
	ASSERT_ERR (s_has_suffix (-1, ""), 0);
	ASSERT_ERR (s_chr (-1, 'a', 0), -1);
	ASSERT_ERR (s_rchr (-1, 'a'), -1);
	ASSERT_ERR (s_find (-1, "a"), -1);
	ASSERT_ERR (s_spn (-1, "a"), 0);
	ASSERT_ERR (s_cspn (-1, "a"), 0);
	ASSERT_ERR (s_strstr (-1, 0, 0), -1);
	ASSERT_ERR (s_isempty (-1), 1);
	ASSERT_ERR (s_strcmp_c (-1, ""), 0);
	ASSERT_ERR (s_to_long (-1), 0);
	ASSERT_ERR (s_is_numeric (-1), 0);
	ASSERT_ERR (s_is_alpha (-1), 0);
	ASSERT_ERR (s_secure_cmp (-1, 0), 1);
	ASSERT_ERR (s_hash (-1), 0);
	ASSERT_ERR (s_lastchar (-1), 0);
	ASSERT_ERR (s_index (-1, 0, 'a'), -1);
	ASSERT_ERR (s_index (0, -1, 'a'), -1);

	s_free (empty);
	s_free (one);
	PASS ();
}

GREATEST_SUITE (string_robustness_suite)
{
	RUN_TEST (test_handle_zero);
	RUN_TEST (test_all_zero_handles_are_empty);
	RUN_TEST (test_invalid_params_return_empty);
	RUN_TEST (test_readonly_zero_and_negative);
	RUN_TEST (test_non_terminated);
	RUN_TEST (test_freed_handle);
	RUN_TEST (test_slice_extremes);
	RUN_TEST (test_replace_robustness);
	RUN_TEST (test_multiple_nulls);
	RUN_TEST (test_s_subcmp);
}

GREATEST_MAIN_DEFS ();

int main (int argc, char **argv)
{
	GREATEST_MAIN_BEGIN ();
	m_init ();
	conststr_init ();
	RUN_SUITE (string_robustness_suite);
	conststr_free ();
	GREATEST_MAIN_END ();
}
