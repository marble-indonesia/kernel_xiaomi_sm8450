/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_UNAME_SPOOF_H
#define _LINUX_UNAME_SPOOF_H

#include <linux/types.h>

#ifdef CONFIG_UNAME_SPOOF
bool uname_spoof_should_spoof(void);
bool uname_spoof_copy_release(char *dst, size_t size);
bool uname_spoof_copy_version(char *dst, size_t size);
bool uname_spoof_copy_compiler(char *dst, size_t size);
#else
static inline bool uname_spoof_should_spoof(void) { return false; }
static inline bool uname_spoof_copy_release(char *dst, size_t size) { return false; }
static inline bool uname_spoof_copy_version(char *dst, size_t size) { return false; }
static inline bool uname_spoof_copy_compiler(char *dst, size_t size) { return false; }
#endif

#endif /* _LINUX_UNAME_SPOOF_H */
