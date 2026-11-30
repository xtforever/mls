/* Verify that a negative line number never overwrites debug line info. */
#include "mls.h"

#include <assert.h>
#include <stdio.h>

int main (void)
{
	m_init ();

	/* A real creation line must survive a free with an unknown line. */
	int h = _m_create (42, __FILE__, __func__, 2, sizeof (int));
	assert (h > 0);
	assert (m_debug_owner_line (h) == 42);
	assert (m_debug_owner_freed (h) == 0);

	_m_free (-1, __FILE__, __func__, h);
	assert (m_debug_owner_line (h) == 42);
	assert (m_debug_owner_freed (h) == 1);

	/* A negative creation line is stored as "unknown" (0), not negative. */
	int u = _m_create (-1, __FILE__, __func__, 2, sizeof (int));
	assert (u > 0);
	assert (m_debug_owner_line (u) == 0);
	assert (m_debug_owner_freed (u) == 0);

	_m_free (-1, __FILE__, __func__, u);
	assert (m_debug_owner_line (u) == 0);
	assert (m_debug_owner_freed (u) == 1);

	m_destruct ();
	puts ("test_debug_negative_ln: OK");
	return 0;
}
