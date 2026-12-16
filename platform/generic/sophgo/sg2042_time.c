// SPDX-License-Identifier: BSD-2-Clause
#include <sbi/riscv_atomic.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_bitops.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_timer.h>
#include "sg2042_time.h"

/* Linux owns TIMER2. Use socket 0's free-running TIMER3 on both sockets. */
#define TIMER3_BASE		0x7030003028UL
#define TIMER_LOAD		((void *)(TIMER3_BASE + 0x00))
#define TIMER_CURRENT		((void *)(TIMER3_BASE + 0x04))
#define TIMER_CONTROL		((void *)(TIMER3_BASE + 0x08))
#define TIMER_ENABLE		BIT(0)
#define TIMER_IRQ_MASK		BIT(2)
#define CLKGEN_ENABLE		((void *)0x7030012000UL)
#define CLK_APBTIMER		BIT(11)
#define CLK_TIMER3		BIT(14)

#define REFRESH_TICKS		BIT(30)

static atomic_t epoch;
static unsigned long refresh_offset;

static u32 timer_count(void)
{
	return ~readl(TIMER_CURRENT);
}

u64 sg2042_pisces_time(void)
{
	u64 base = atomic_read(&epoch);

	return base + (u32)(timer_count() - (u32)base);
}

/*
 * Move the epoch forward with an AMO. Many harts refresh at about the same
 * time, and an AMO needs no retry loop. The largest value wins, so the
 * epoch never moves back.
 */
static void advance_epoch(u64 value)
{
	__asm__ __volatile__("amomaxu.d zero, %1, %0"
			     : "+A" (epoch.counter) : "r" (value) : "memory");
}

/*
 * Keep a recent sample even when S-mode has stopped its timer. Each
 * online hart participates so no one hart must stay online.
 */
static void refresh_time(struct sbi_timer_event *event,
			 struct sbi_timer_event_restart *restart)
{
	u64 base = atomic_read(&epoch);
	u32 delta = timer_count() - (u32)base;

	if (delta >= REFRESH_TICKS)
		advance_epoch(base + delta);

	restart->required = true;
	restart->next_event = sbi_timer_value() + REFRESH_TICKS;
}

static int start_timer(void)
{
	u32 gates = readl(CLKGEN_ENABLE);
	u32 start;

	writel(gates | CLK_APBTIMER | CLK_TIMER3, CLKGEN_ENABLE);
	writel(TIMER_IRQ_MASK, TIMER_CONTROL);
	writel(~0U, TIMER_LOAD);
	writel(TIMER_IRQ_MASK | TIMER_ENABLE, TIMER_CONTROL);

	start = timer_count();
	sbi_timer_udelay(10);
	if (timer_count() == start)
		return SBI_EIO;
	atomic_write(&epoch, timer_count());
	return 0;
}

int sg2042_pisces_time_init(bool cold_boot)
{
	struct sbi_timer_event *event;
	int rc;

	if (cold_boot) {
		refresh_offset = sbi_scratch_alloc_type_offset(struct sbi_timer_event);
		if (!refresh_offset)
			return SBI_ENOMEM;
		rc = start_timer();
		if (rc)
			return rc;
	}

	event = sbi_scratch_thishart_offset_ptr(refresh_offset);
	SBI_INIT_TIMER_EVENT(event, refresh_time, NULL, NULL);
	sbi_timer_event_start(event, sbi_timer_value() + REFRESH_TICKS);
	return 0;
}
