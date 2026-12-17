// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/utsname.h>
#include <linux/uname_spoof.h>

static int version_proc_show(struct seq_file *m, void *v)
{
#ifdef CONFIG_UNAME_SPOOF
	if (uname_spoof_should_spoof()) {
		char rel[__NEW_UTS_LEN + 1];
		char ver[__NEW_UTS_LEN + 1];
		char comp[512];
		bool has_rel = uname_spoof_copy_release(rel, sizeof(rel));
		bool has_ver = uname_spoof_copy_version(ver, sizeof(ver));
		bool has_comp = uname_spoof_copy_compiler(comp, sizeof(comp));

		if (has_comp) {
			seq_printf(m, "%s version %s %s %s\n",
				utsname()->sysname,
				has_rel ? rel : utsname()->release,
				comp,
				has_ver ? ver : utsname()->version);
			return 0;
		}
		seq_printf(m, linux_proc_banner,
			utsname()->sysname,
			has_rel ? rel : utsname()->release,
			has_ver ? ver : utsname()->version);
		return 0;
	}
#endif
	seq_printf(m, linux_proc_banner,
		utsname()->sysname,
		utsname()->release,
		utsname()->version);
	return 0;
}

static int __init proc_version_init(void)
{
	proc_create_single("version", 0, NULL, version_proc_show);
	return 0;
}
fs_initcall(proc_version_init);
