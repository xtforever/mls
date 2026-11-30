/* Self-check for the historic v_* / se_* / escape_* compatibility module. */
#include "m_legacy.h"
#include "m_tool.h"
#include "mls.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_variables (void)
{
	int vs = v_init ();
	assert (vs > 0);
	assert (v_set (vs, "name", "world", VAR_APPEND) > 0);
	assert (strcmp (v_get (vs, "name", 1), "world") == 0);
	assert (v_len (vs, "name") == 1);

	int key = v_lookup (vs, "list");
	v_kset (key, "a", VAR_APPEND);
	v_kset (key, "b", VAR_APPEND);
	assert (v_klen (key) == 2);
	assert (strcmp (v_kget (key, 1), "a") == 0);
	assert (strcmp (v_kget (key, 2), "b") == 0);
	assert (v_find_key (vs, "list") >= 0);
	assert (v_find_key (vs, "missing") < 0);

	v_kclr (key);
	assert (v_klen (key) == 0);
	v_remove (vs, "name");
	assert (v_find_key (vs, "name") < 0);

	v_free (vs);
}

static void test_expansion (void)
{
	int vs = v_init ();
	v_set (vs, "name", "world", VAR_APPEND);
	v_set (vs, "items", "a", VAR_APPEND);
	v_set (vs, "items", "b", VAR_APPEND);

	str_exp_t se;
	se_init (&se);
	se_parse (&se, "hi $name");
	assert (strcmp (se_expand (&se, vs, 0), "hi world") == 0);
	se_free (&se);

	assert (strcmp (se_string (vs, "$items[0]-$items[1]"), "a-b") == 0);
	assert (strcmp (se_string (vs, "$items[*]"), "a,b") == 0);

	v_free (vs);
}

static void test_escape (void)
{
	int h = escape_str (0, "a'b\\c\nd");
	assert (strcmp (m_str (h), "a\\'b\\\\c\\nd") == 0);
	m_free (h);
}

static void test_compare (void)
{
	int h = s_cstrdup ("abc");
	assert (mstrcmp (h, 0, "abc") == 0);
	assert (mstrcmp (h, 1, "bc") == 0);
	assert (mstrcmp (h, 0, "abd") != 0);
	m_free (h);

	int num = s_cstrdup ("123");
	int p = 0;
	long val = 0;
	assert (mstr_to_long (num, &p, &val) == 0);
	assert (val == 123);
	m_free (num);
}

static void test_sort_and_helpers (void)
{
	int h = m_create (4, sizeof (int));
	int vals[] = {3, 1, 2};
	for (int i = 0; i < 3; i++)
		m_put (h, &vals[i]);
	m_qsort (h, compare_int);
	assert (INT (h, 0) == 1 && INT (h, 1) == 2 && INT (h, 2) == 3);
	m_free (h);

	int list = m_split_list ("a:b:c", ":");
	assert (m_len (list) == 3);
	assert (strcmp (m_str (INT (list, 0)), "a") == 0);
	assert (strcmp (m_str (INT (list, 2)), "c") == 0);
	m_free_list (list);

	int buf = leftstr (0, 0, "abc:def", ':');
	assert (strcmp (m_str (buf), "abc") == 0);
	m_free (buf);
}

static void test_conststr (void)
{
	m_init ();
	int h = s_cstrdup ("legacy-const");
	assert (conststr_find_c ("legacy-const") == h);
	assert (conststr_find_c ("not-registered") == 0);
	m_free (h);
	m_destruct ();
}

int main (void)
{
	m_init ();
	test_variables ();
	test_expansion ();
	test_escape ();
	test_compare ();
	test_sort_and_helpers ();
	m_destruct ();

	test_conststr ();
	puts ("test_legacy_compat: OK");
	return 0;
}
