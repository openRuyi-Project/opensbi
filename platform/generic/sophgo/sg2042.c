/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Authors:
 *   Inochi Amaoto <inochiama@outlook.com>
 *
 */

#include <libfdt.h>
#include <platform_override.h>
#include "sg2042_nvram.h"
#include "sg2042_time.h"
#include <thead/c9xx_encoding.h>
#include <thead/c9xx_errata.h>
#include <thead/c9xx_pmu.h>
#include <sbi/riscv_asm.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_const.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_hart_pmp.h>
#include <sbi/sbi_platform.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_string.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/timer/aclint_mtimer.h>

#define SOPHGO_SG2042_TIMER_BASE	0x70ac000000ULL
#define SOPHGO_SG2042_TIMER_SIZE	0x10000UL
#define SOPHGO_SG2042_TIMERS_PER_SOCKET	16
#define SOPHGO_SG2042_HARTS_PER_TIMER	4

/*
 * Each timer bank also has a page of supervisor timer compare registers,
 * one for each HART of the cluster. A compare register raises the
 * supervisor timer interrupt of its HART when MXSTATUS.CLINTEE is set.
 */
#define SOPHGO_SG2042_STIMECMP_COMPAT	"thead,c900-aclint-stimer"
#define SOPHGO_SG2042_STIMECMP_OFFSET	0xd000UL
#define SOPHGO_SG2042_STIMECMP_ORDER	12

static bool sg2042_stimecmp_enabled;
static bool dual_socket;

static unsigned long sg2042_stimecmp_page(u32 hartid)
{
	return SOPHGO_SG2042_TIMER_BASE + SOPHGO_SG2042_STIMECMP_OFFSET +
	       (hartid / SOPHGO_SG2042_HARTS_PER_TIMER) *
	       SOPHGO_SG2042_TIMER_SIZE;
}

/* Keep the compare register from raising an interrupt until S-mode uses it. */
static void sg2042_stimecmp_park(void)
{
	u32 hartid = current_hartid();
	volatile u32 *cmp = (volatile u32 *)(sg2042_stimecmp_page(hartid) +
			(hartid % SOPHGO_SG2042_HARTS_PER_TIMER) * sizeof(u64));

	writel(-1U, &cmp[0]);
	writel(-1U, &cmp[1]);
	if (dual_socket)
		csr_clear(THEAD_C9XX_CSR_MXSTATUS, THEAD_C9XX_MXSTATUS_CLINTEE);
	else
		csr_set(THEAD_C9XX_CSR_MXSTATUS, THEAD_C9XX_MXSTATUS_CLINTEE);
}

/* Check that a per-HART PMP region can give each HART its compare page. */
static bool sg2042_stimecmp_usable(void)
{
	struct sbi_scratch *scratch = sbi_scratch_thishart_ptr();
	struct sbi_domain_memregion *reg;
	struct sbi_domain *dom;
	unsigned int count = 1;

	if (sbi_hart_has_extension(scratch, SBI_HART_EXT_SMEPMP) ||
	    sbi_hart_pmp_log2gran(scratch) > SOPHGO_SG2042_STIMECMP_ORDER)
		return false;

	sbi_domain_for_each(dom) {
		if (dom != &root)
			return false;
	}

	sbi_domain_for_each_memregion(&root, reg)
		count++;

	return count <= sbi_hart_pmp_count(scratch);
}

/* S-mode must not use compare registers that it cannot access. */
static int sg2042_stimecmp_fdt_disable(void *fdt)
{
	int node = -1;

	while ((node = fdt_node_offset_by_compatible(fdt, node,
				SOPHGO_SG2042_STIMECMP_COMPAT)) >= 0) {
		if (fdt_setprop_string(fdt, node, "status", "disabled"))
			return SBI_EFAIL;
	}

	return 0;
}

/* Give each HART S-mode access to the compare page of its own cluster only. */
static int sg2042_pmp_hart_region(struct sbi_domain *dom,
				  struct sbi_domain_memregion *reg)
{
	if (!sg2042_stimecmp_enabled || dom != &root)
		return SBI_ENOENT;

	reg->base = sg2042_stimecmp_page(current_hartid());
	reg->order = SOPHGO_SG2042_STIMECMP_ORDER;
	reg->flags = SBI_DOMAIN_MEMREGION_MMIO |
		     SBI_DOMAIN_MEMREGION_SHARED_SURW_MRW;
	return 0;
}

static int sophgo_sg2042_early_init(bool cold_boot)
{
	int rc;

	rc = generic_early_init(cold_boot);
	if (rc)
		return rc;

	sg2042_stimecmp_park();
	thead_register_tlb_flush_trap_handler();

	if (dual_socket)
		return sg2042_pisces_time_init(cold_boot);

	return 0;
}

static int sophgo_sg2042_extensions_init(bool cold_boot)
{
	int rc;

	rc = generic_extensions_init(cold_boot);
	if (rc)
		return rc;

	/*
	 * The four-hart clusters use consecutive timer banks, including the
	 * clusters on the second socket. Combine them in one PMP region.
	 */
	if (cold_boot) {
		const void *fdt = fdt_get_address();
		unsigned int sockets = dual_socket ? 2 : 1;

		rc = sbi_domain_root_add_memrange(
				(ulong)SOPHGO_SG2042_TIMER_BASE,
				SOPHGO_SG2042_TIMER_SIZE *
				SOPHGO_SG2042_TIMERS_PER_SOCKET * sockets,
				MTIMER_REGION_ALIGN,
				(SBI_DOMAIN_MEMREGION_MMIO |
				 SBI_DOMAIN_MEMREGION_M_READABLE |
				 SBI_DOMAIN_MEMREGION_M_WRITABLE));
		if (rc)
			return rc;
		rc = sg2042_nvram_init(fdt);
		if (rc)
			return rc;
	}

	thead_c9xx_register_pmu_device();
	return 0;
}

static int sophgo_sg2042_final_init(bool cold_boot)
{
	int rc;

	rc = generic_final_init(cold_boot);
	if (rc || !cold_boot || dual_socket)
		return rc;

	if (!sg2042_stimecmp_usable()) {
		sbi_printf("%s: cannot give S-mode access to the timer compare registers\n",
			   __func__);
		return sg2042_stimecmp_fdt_disable(fdt_get_address_rw());
	}

	sg2042_stimecmp_enabled = true;
	return 0;
}

static int sophgo_sg2042_platform_init(const void *fdt, int nodeoff, const struct fdt_match *match)
{
	dual_socket = !fdt_node_check_compatible(fdt, 0, "sophgo,sg2042-dual");
	generic_platform_ops.emulate_time = dual_socket ? sg2042_pisces_time : NULL;

	generic_platform_ops.early_init = sophgo_sg2042_early_init;
	generic_platform_ops.extensions_init = sophgo_sg2042_extensions_init;
	generic_platform_ops.final_init = sophgo_sg2042_final_init;
	if (!dual_socket)
		generic_platform_ops.pmp_hart_region = sg2042_pmp_hart_region;

	return 0;
}

static const struct fdt_match sophgo_sg2042_match[] = {
	{ .compatible = "sophgo,sg2042" },
	{ },
};

const struct fdt_driver sophgo_sg2042 = {
	.match_table		= sophgo_sg2042_match,
	.init			= sophgo_sg2042_platform_init,
};
