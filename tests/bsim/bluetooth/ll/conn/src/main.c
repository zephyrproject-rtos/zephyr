/*
 * Copyright (c) 2018 Oticon A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bstests.h"

extern struct bst_test_list *test_empty_install(struct bst_test_list *tests);
extern struct bst_test_list *test_connect1_install(struct bst_test_list *tests);
extern struct bst_test_list *test_connect2_install(struct bst_test_list *tests);
extern struct bst_test_list *test_scan_window_install(struct bst_test_list *tests);
extern struct bst_test_list *test_dual_role_setup_install(struct bst_test_list *tests);

bst_test_install_t test_installers[] = {
	test_empty_install,
	test_connect1_install,
	test_connect2_install,
	test_scan_window_install,
	test_dual_role_setup_install,
	NULL
};

int main(void)
{
	bst_main();
	return 0;
}
