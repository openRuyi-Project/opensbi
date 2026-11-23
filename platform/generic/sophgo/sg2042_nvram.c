// SPDX-License-Identifier: BSD-2-Clause
/*
 * SG2042 SPI1 variable store. The SPIFMC command sequence follows
 * SOPHGO's SpifmcDxe and the SG2042 EDK II SPI NOR driver.
 */
#include <libfdt.h>
#include <sbi/riscv_io.h>
#include <sbi/riscv_locks.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_ecall.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_string.h>
#include <sbi/sbi_timer.h>
#include <sbi/sbi_trap.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include "sg2042_nvram.h"

#define SG2042_NV_EID		0x08534e56 /* Experimental, "SNV" */
#define SG2042_NV_ABI		0x534e5601
enum { NV_PROBE, NV_READ, NV_PROGRAM, NV_ERASE };

#define SPI1			0x7002180000UL
#define CLK_ENABLE		0x7030012000UL
#define CLK_AHB_SF		(1U << 9)
#define SCP_TABLE		0x600000
#define SCP_MAGIC		0x55aa55aa
#define NV_BASE			0x700000
#define NV_SIZE			0x90000
#define SECTOR_SIZE		4096
#define PAGE_SIZE_NOR		256

#define DMMR			0x0c
#define CE_CTRL			0x04
#define TRAN_CTRL		0x10
#define TRAN_COUNT		0x14
#define FIFO			0x18
#define FIFO_COUNT		0x20
#define INT_STATUS		0x28
#define RX			(1U << 0)
#define TX			(1U << 1)
#define WITH_COMMAND		(1U << 11)
#define FIFO_TRIGGER_8		(3U << 12)
#define GO			(1U << 15)
#define NO_ADDRESS		(~0U)
#define REG(off)		((void *)(SPI1 + (off)))

static spinlock_t nv_lock = SPIN_LOCK_INITIALIZER;
static bool partition_valid;

static int wait_reg(unsigned int reg, u32 mask, u32 expected)
{
	u64 start = sbi_timer_value();
	u64 ticks = sbi_timer_frequency() / 10; /* 100 ms */

	do {
		if ((readl(REG(reg)) & mask) == expected)
			return 0;
	} while (sbi_timer_value() - start < ticks);
	return SBI_ETIMEDOUT;
}

static int command(u8 op, u32 addr, u8 *data, unsigned int len, bool read)
{
	u32 mode = WITH_COMMAND | GO;
	unsigned int i, n;
	int rc;

	if (!(readl((void *)CLK_ENABLE) & CLK_AHB_SF))
		return SBI_EINVALID_STATE;
	writel(0, REG(DMMR));
	writel(0, REG(CE_CTRL));
	writel(0, REG(FIFO_COUNT));
	writeb(op, REG(FIFO));
	if (addr != NO_ADDRESS) {
		mode |= 4U << 8;
		for (i = 4; i; i--)
			writeb(addr >> ((i - 1) * 8), REG(FIFO));
		if (!read && len)
			mode |= FIFO_TRIGGER_8;
	} else if (read) {
		mode |= TX;
		for (i = 0; i < len; i++)
			writeb(0xff, REG(FIFO));
	}
	if (len)
		mode |= read ? RX : TX;
	writel(0, REG(INT_STATUS));
	writel(len, REG(TRAN_COUNT));
	writel(mode, REG(TRAN_CTRL));

	if (addr == NO_ADDRESS && read) {
		rc = wait_reg(INT_STATUS, 1, 1);
		if (rc)
			return rc;
		for (i = 0; i < len; i++)
			data[i] = readb(REG(FIFO));
	} else if (len) {
		rc = read ? wait_reg(INT_STATUS, 4, 4) : wait_reg(FIFO_COUNT, 15, 0);
		if (rc)
			return rc;
		if (!read)
			writel(0, REG(FIFO_COUNT));
		while (len) {
			n = len < 8 ? len : 8;
			rc = wait_reg(FIFO_COUNT, 15, read ? n : 0);
			if (rc)
				return rc;
			for (i = 0; i < n; i++, data++) {
				if (read)
					*data = readb(REG(FIFO));
				else
					writeb(*data, REG(FIFO));
			}
			len -= n;
		}
	}
	return wait_reg(INT_STATUS, 1, 1);
}

static int probe_partition(void)
{
	struct {
		u32 magic;
		char name[32];
		u32 offset, size, flags;
		u64 load;
	} entry;
	u8 id[3];
	int rc = command(0x9f, NO_ADDRESS, id, sizeof(id), true);

	if (rc)
		return rc;
	if (id[2] != 0x1a || !((id[0] == 0xc8 && id[1] == 0x67) ||
			       (id[0] == 0xc2 && id[1] == 0x20)))
		return SBI_ENOTSUPP;
	for (u32 i = 0; i + sizeof(entry) <= SECTOR_SIZE; i += sizeof(entry)) {
		rc = command(0x13, SCP_TABLE + i, (u8 *)&entry, sizeof(entry), true);
		if (rc)
			return rc;
		if (entry.magic != SCP_MAGIC)
			break;
		if (!sbi_memcmp(entry.name, "ruyi-vars", sizeof("ruyi-vars")) &&
		    entry.offset == NV_BASE && entry.size == NV_SIZE)
			return 0;
	}
	return SBI_ENOTSUPP;
}

static int modify(u8 op, u32 addr, u8 *data, unsigned int len)
{
	u64 start;
	u8 sr;
	int rc = command(0x06, NO_ADDRESS, NULL, 0, false);

	if (!rc)
		rc = command(0x05, NO_ADDRESS, &sr, 1, true);
	if (rc)
		return rc;
	if (!(sr & 2))
		return SBI_EDENIED;
	rc = command(op, addr, data, len, false);
	if (rc)
		return rc;
	start = sbi_timer_value();
	do {
		rc = command(0x05, NO_ADDRESS, &sr, 1, true);
		if (rc || !(sr & 1))
			return rc;
	} while (sbi_timer_value() - start < 2UL * sbi_timer_frequency());
	return SBI_ETIMEDOUT;
}

static int nv_handle(unsigned long extid, unsigned long fid,
		     struct sbi_trap_regs *regs, struct sbi_ecall_return *out)
{
	unsigned long offset = regs->a0, len = regs->a1;
	unsigned long words[] = { regs->a2, regs->a3, regs->a4, regs->a5 };
	unsigned long value = 0;
	int rc = SBI_EINVAL;

	if (sbi_domain_thishart_ptr() != &root)
		return SBI_EDENIED;
	if (fid > NV_ERASE)
		return SBI_ENOTSUPP;
	if (!spin_trylock(&nv_lock))
		return SBI_EINVALID_STATE;
	if (!partition_valid) {
		rc = probe_partition();
		if (rc)
			goto done;
		partition_valid = true;
	}
	if (fid == NV_PROBE) {
		out->value = SG2042_NV_ABI;
		rc = 0;
		goto done;
	}
	rc = SBI_EINVAL;
	if (offset >= NV_SIZE || len > NV_SIZE - offset)
		goto done;
	switch (fid) {
	case NV_READ:
		if (len && len <= sizeof(value)) {
			rc = command(0x13, NV_BASE + offset, (u8 *)&value, len, true);
			if (!rc)
				out->value = value;
		}
		break;
	case NV_PROGRAM:
		if (len && len <= sizeof(words) && len <= PAGE_SIZE_NOR - offset % PAGE_SIZE_NOR)
			rc = modify(0x12, NV_BASE + offset, (u8 *)words, len);
		break;
	case NV_ERASE:
		if (!len && !(offset % SECTOR_SIZE))
			rc = modify(0x21, NV_BASE + offset, NULL, 0);
		break;
	}
done:
	spin_unlock(&nv_lock);
	return rc;
}

static struct sbi_ecall_extension nv_ext = {
	.name = "sgnv",
	.extid_start = SG2042_NV_EID,
	.extid_end = SG2042_NV_EID,
	.experimental = true,
	.handle = nv_handle,
};

int sg2042_nvram_init(const void *fdt)
{
	int node = -1;
	u64 addr, size;

	/* Only register on a board which actually describes the SPI1 controller. */
	while ((node = fdt_node_offset_by_compatible(fdt, node, "sophgo,sg2042-spifmc-nor")) >= 0) {
		if (fdt_node_is_enabled(fdt, node) &&
		    !fdt_get_node_addr_size(fdt, node, 0, &addr, &size) &&
		    addr == SPI1 && size >= 4096)
			return sbi_ecall_register_extension(&nv_ext);
	}
	return 0;
}
