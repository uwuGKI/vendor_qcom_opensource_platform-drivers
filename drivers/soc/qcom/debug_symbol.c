// SPDX-License-Identifier: GPL-2.0-only
/*
 * kallsyms.c: in-kernel printing of symbolic oopses and stack traces.
 *
 * Rewritten and vastly simplified by Rusty Russell for in-kernel
 * module loader:
 *   Copyright 2002 Rusty Russell <rusty@rustcorp.com.au> IBM Corporation
 *
 * ChangeLog:
 *
 * (25/Aug/2004) Paulo Marques <pmarques@grupopie.com>
 *      Changed the compression method from stem compression to "table lookup"
 *      compression (see scripts/kallsyms.c for a more complete description)
 *
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 * This driver is based on Google Debug Kinfo Driver
 */

#define pr_fmt(fmt) "DebugSymbol: " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/kallsyms.h>
#include "debug_symbol.h"
/* Use the ABI of the built-in producer from this kernel build. */
#include <drivers/android/debug_kinfo.h>

struct debug_symbol_data {
	const int *offsets;
	const u8 *names;
	unsigned int num_syms;
	unsigned long relative_base;
	const char *token_table;
	const u16 *token_index;
};

static void *debug_symbol_vaddr;

static int debug_symbol_get_data(struct debug_symbol_data *symbols)
{
	struct kernel_all_info *kainfo;
	struct kernel_info info;
	u32 expected_checksum, checksum = 0, word;
	size_t offset;

	if (!debug_symbol_vaddr)
		return -EINVAL;

	kainfo = (struct kernel_all_info *)debug_symbol_vaddr;
	if (READ_ONCE(kainfo->magic_number) != DEBUG_KINFO_MAGIC) {
		pr_debug("debug_symbol is not available now\n");
		return -EPROBE_DEFER;
	}

	/* The producer can update build_info and its checksum after publication. */
	expected_checksum = READ_ONCE(kainfo->combined_checksum);
	smp_rmb();
	memcpy(&info, &kainfo->info, sizeof(info));
	smp_rmb();
	if (READ_ONCE(kainfo->magic_number) != DEBUG_KINFO_MAGIC ||
	    READ_ONCE(kainfo->combined_checksum) != expected_checksum)
		return -EPROBE_DEFER;
	for (offset = 0; offset < sizeof(info); offset += sizeof(word)) {
		memcpy(&word, (const u8 *)&info + offset, sizeof(word));
		checksum ^= word;
	}
	if (checksum != expected_checksum)
		return -EPROBE_DEFER;
	if (!info.num_syms || info.bit_per_long != BITS_PER_LONG ||
	    info.name_len != KSYM_NAME_LEN || !info._relative_pa ||
	    !info._offsets_pa || !info._names_pa ||
	    !info._token_table_pa || !info._token_index_pa)
		return -EINVAL;

	/* 6.18 always stores unsigned offsets from kallsyms_relative_base. */
	symbols->offsets = (const int *)__phys_to_kimg(info._offsets_pa);
	symbols->names = (const u8 *)__phys_to_kimg(info._names_pa);
	symbols->num_syms = info.num_syms;
	symbols->relative_base = __phys_to_kimg(info._relative_pa);
	symbols->token_table = (const char *)__phys_to_kimg(info._token_table_pa);
	symbols->token_index = (const u16 *)__phys_to_kimg(info._token_index_pa);

	return 0;
}

int debug_symbol_avaliable(void)
{
	struct debug_symbol_data symbols;

	return debug_symbol_get_data(&symbols);
}
EXPORT_SYMBOL(debug_symbol_avaliable);

/* In line with kallsyms_expand_symbol from kernel/kallsyms.c */
static unsigned int debug_symbol_expand_symbol(const struct debug_symbol_data *symbols,
					   unsigned int off,
					   char *result, size_t maxlen)
{
	int len, skipped_first = 0;
	const char *tptr;
	const u8 *data;

	data = &symbols->names[off];
	len = *data;
	data++;

	off++;
	if (len & 0x80) {
		len = (len & 0x7f) | (*data << 7);
		data++;
		off++;
	}
	off += len;

	while (len) {
		tptr = &symbols->token_table[symbols->token_index[*data]];
		data++;
		len--;

		while (*tptr) {
			if (skipped_first) {
				if (maxlen <= 1)
					goto tail;
				*result = *tptr;
				result++;
				maxlen--;
			} else
				skipped_first = 1;
			tptr++;
		}
	}

tail:
	if (maxlen)
		*result = '\0';

	return off;
}

/* In line with kallsyms_sym_address from kernel/kallsyms.c */
static unsigned long debug_symbol_sym_address(const struct debug_symbol_data *symbols,
					      int idx)
{
	return symbols->relative_base + (u32)symbols->offsets[idx];
}

/* In line with cleanup_symbol_name from kernel/kallsyms.c */
static bool cleanup_symbol_name(char *s)
{
	char *res;

	if (!IS_ENABLED(CONFIG_LTO_CLANG))
		return false;

	res = strnchr(s, KSYM_NAME_LEN, '.');
	if (res) {
		*res = '\0';
		return true;
	}

	if (!IS_ENABLED(CONFIG_CFI_CLANG) ||
	    !IS_ENABLED(CONFIG_LTO_CLANG_THIN) ||
	    CONFIG_CLANG_VERSION >= 130000)
		return false;

	res = strrchr(s, '$');
	if (res) {
		*res = '\0';
		return true;
	}

	return false;
}

/* In line with kallsyms_lookup_name from kernel/kallsyms.c */
unsigned long debug_symbol_lookup_name(const char *name)
{
	struct debug_symbol_data symbols;
	char namebuf[KSYM_NAME_LEN];
	unsigned long i;
	unsigned int off;

	if (!name || !*name || debug_symbol_get_data(&symbols))
		return 0;

	for (i = 0, off = 0; i < symbols.num_syms; i++) {
		off = debug_symbol_expand_symbol(&symbols, off, namebuf, ARRAY_SIZE(namebuf));

		if (strcmp(namebuf, name) == 0)
			return debug_symbol_sym_address(&symbols, i);

		if (cleanup_symbol_name(namebuf) && strcmp(namebuf, name) == 0)
			return debug_symbol_sym_address(&symbols, i);
	}
	return 0;
}
EXPORT_SYMBOL(debug_symbol_lookup_name);

static int __init debug_symbol_init(void)
{
	struct device_node *node, *rmem_node;
	struct reserved_mem *rmem;

	node = of_find_compatible_node(NULL, NULL, "google,debug-kinfo");
	if (!node) {
		pr_err("cannot get compatible node\n");
		goto out;
	}

	rmem_node = of_parse_phandle(node, "memory-region", 0);
	of_node_put(node);
	if (!rmem_node) {
		pr_err("cannot get memory region\n");
		goto out;
	}

	rmem = of_reserved_mem_lookup(rmem_node);
	of_node_put(rmem_node);
	if (!rmem) {
		pr_err("cannot get reserved memory\n");
		goto out;
	}
	if (!rmem->base || rmem->size < sizeof(struct kernel_all_info)) {
		pr_err("reserved memory is too small for kernel information\n");
		goto out;
	}
	if (rmem->priv) {
		debug_symbol_vaddr = rmem->priv;
		goto out;
	}

	debug_symbol_vaddr = memremap(rmem->base, rmem->size, MEMREMAP_WB);
	if (!debug_symbol_vaddr) {
		pr_err("failed to map reserved memory\n");
		goto out;
	}

	memset(debug_symbol_vaddr, 0, sizeof(struct kernel_all_info));
	/* The built-in producer retains this mapping for the rest of the boot. */
	WRITE_ONCE(rmem->priv, debug_symbol_vaddr);

out:
	return 0;
}
arch_initcall(debug_symbol_init);

MODULE_DESCRIPTION("QCOM Debug Symbol driver");
MODULE_LICENSE("GPL v2");

MODULE_IMPORT_NS("DMA_BUF");
