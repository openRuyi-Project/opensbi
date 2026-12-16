/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2021 SiFive
 * Copyright (c) 2021 Western Digital Corporation or its affiliates.
 *
 * Authors:
 *   Green Wan <green.wan@sifive.com>
 *   Anup Patel <anup.patel@wdc.com>
 */

#include <libfdt.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_ecall_interface.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_system.h>
#include <sbi/sbi_timer.h>
#include <sbi_utils/fdt/fdt_driver.h>
#include <sbi_utils/fdt/fdt_fixup.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/gpio/fdt_gpio.h>

struct gpio_reset {
	struct gpio_pin pin;
	u32 active_delay;
	u32 inactive_delay;
	char path[64];
};

static struct gpio_reset poweroff;
static struct gpio_reset restart;

static struct gpio_reset *gpio_reset_get(bool is_restart, u32 type)
{
	struct gpio_reset *reset = NULL;

	switch (type) {
	case SBI_SRST_RESET_TYPE_SHUTDOWN:
		if (!is_restart)
			reset = &poweroff;
		break;
	case SBI_SRST_RESET_TYPE_COLD_REBOOT:
	case SBI_SRST_RESET_TYPE_WARM_REBOOT:
		if (is_restart)
			reset = &restart;
		break;
	}

	if (reset && !reset->pin.chip)
		reset = NULL;

	return reset;
}

static void gpio_reset_exec(struct gpio_reset *reset)
{
	if (reset) {
		/* drive it active, also inactive->active edge */
		gpio_direction_output(&reset->pin, 1);
		sbi_timer_mdelay(reset->active_delay);

		/* drive inactive, also active->inactive edge */
		gpio_set(&reset->pin, 0);
		sbi_timer_mdelay(reset->inactive_delay);

		/* drive it active, also inactive->active edge */
		gpio_set(&reset->pin, 1);
	}
	/* hang !!! */
	sbi_hart_hang();
}

static int gpio_system_poweroff_check(u32 type, u32 reason)
{
	if (gpio_reset_get(false, type))
		return 128;

	return 0;
}

static void gpio_system_poweroff(u32 type, u32 reason)
{
	gpio_reset_exec(gpio_reset_get(false, type));
}

static struct sbi_system_reset_device gpio_poweroff = {
	.name = "gpio-poweroff",
	.system_reset_check = gpio_system_poweroff_check,
	.system_reset = gpio_system_poweroff
};

static int gpio_system_restart_check(u32 type, u32 reason)
{
	if (gpio_reset_get(true, type))
		return 128;

	return 0;
}

static void gpio_system_restart(u32 type, u32 reason)
{
	gpio_reset_exec(gpio_reset_get(true, type));
}

static struct sbi_system_reset_device gpio_restart = {
	.name = "gpio-restart",
	.system_reset_check = gpio_system_restart_check,
	.system_reset = gpio_system_restart
};

/* The firmware owns the GPIO lines, so S-mode must not use the nodes. */
static void gpio_reset_fixup_node(void *fdt, const char *path)
{
	int nodeoff;

	if (!path[0])
		return;

	nodeoff = fdt_path_offset(fdt, path);
	if (nodeoff >= 0)
		fdt_setprop_string(fdt, nodeoff, "status", "reserved");
}

static void gpio_reset_fixup(struct fdt_general_fixup *f, void *fdt)
{
	gpio_reset_fixup_node(fdt, poweroff.path);
	gpio_reset_fixup_node(fdt, restart.path);
}

static struct fdt_general_fixup gpio_reset_general_fixup = {
	.name = "gpio-reset-fixup",
	.do_fixup = gpio_reset_fixup,
};

static u32 gpio_delay_ms(const void *fdt, int nodeoff, const char *prop)
{
	const fdt32_t *val;
	int len;

	val = fdt_getprop(fdt, nodeoff, prop, &len);
	return val && len == sizeof(*val) ? fdt32_to_cpu(*val) : 100;
}

static int gpio_reset_init(const void *fdt, int nodeoff,
			   const struct fdt_match *match)
{
	int rc;
	bool is_restart = (ulong)match->data;
	const char *dir_prop = is_restart ? "open-source" : "input";
	const char *active = is_restart ? "active-delay" : "active-delay-ms";
	const char *inactive = is_restart ? "inactive-delay" : "inactive-delay-ms";
	struct gpio_reset *reset = is_restart ? &restart : &poweroff;

	rc = fdt_gpio_pin_get(fdt, nodeoff, 0, &reset->pin);
	if (rc)
		return rc;

	if (fdt_getprop(fdt, nodeoff, dir_prop, NULL)) {
		rc = gpio_direction_input(&reset->pin);
		if (rc)
			return rc;
	}

	reset->active_delay = gpio_delay_ms(fdt, nodeoff, active);
	reset->inactive_delay = gpio_delay_ms(fdt, nodeoff, inactive);

	if (fdt_get_path(fdt, nodeoff, reset->path, sizeof(reset->path)))
		reset->path[0] = '\0';

	rc = fdt_register_general_fixup(&gpio_reset_general_fixup);
	if (rc && rc != SBI_EALREADY)
		return rc;

	if (is_restart)
		sbi_system_reset_add_device(&gpio_restart);
	else
		sbi_system_reset_add_device(&gpio_poweroff);

	return 0;
}

static const struct fdt_match gpio_poweroff_match[] = {
	{ .compatible = "gpio-poweroff", .data = (const void *)false },
	{ },
};

const struct fdt_driver fdt_poweroff_gpio = {
	.match_table = gpio_poweroff_match,
	.init = gpio_reset_init,
};

static const struct fdt_match gpio_reset_match[] = {
	{ .compatible = "gpio-restart", .data = (const void *)true },
	{ },
};

const struct fdt_driver fdt_reset_gpio = {
	.match_table = gpio_reset_match,
	.init = gpio_reset_init,
};
