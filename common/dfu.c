// SPDX-License-Identifier: GPL-2.0+
/*
 * dfu.c -- dfu command
 *
 * Copyright (C) 2015
 * Lukasz Majewski <l.majewski@majess.pl>
 *
 * Copyright (C) 2012 Samsung Electronics
 * authors: Andrzej Pietrasiewicz <andrzej.p@samsung.com>
 *	    Lukasz Majewski <l.majewski@samsung.com>
 */

#include <common.h>
#include <command.h>
#include <log.h>
#include <watchdog.h>
#include <dfu.h>
#include <console.h>
#include <g_dnl.h>
#include <usb.h>
#include <net.h>

#define DFU_DETACH_DRAIN_ITERATIONS	10000
#define DFU_MANIFEST_ERROR_GRACE_MS	5000

int run_usb_dnl_gadget(int usbctrl_index, char *usb_dnl_gadget)
{
	bool dfu_reset = false;
	bool manifest_error_reported = false;
	ulong manifest_error_start = 0;
	int ret, i = 0;

	ret = usb_gadget_initialize(usbctrl_index);
	if (ret) {
		pr_err("usb_gadget_initialize failed\n");
		return CMD_RET_FAILURE;
	}
	g_dnl_clear_detach();
	ret = g_dnl_register(usb_dnl_gadget);
	if (ret) {
		pr_err("g_dnl_register failed");
		return CMD_RET_FAILURE;
	}

#ifdef CONFIG_DFU_TIMEOUT
	unsigned long start_time = get_timer(0);
#endif

	while (1) {
		if (g_dnl_detach()) {
			/*
			 * Check if USB bus reset is performed after detach,
			 * which indicates that -R switch has been passed to
			 * dfu-util. In this case reboot the device
			 */
			if (dfu_usb_get_reset() &&
			    dfu_manifest_poll() != DFU_MANIFEST_BUSY) {
				dfu_reset = true;
				goto exit;
			}

			/*
			 * This extra number of usb_gadget_handle_interrupts()
			 * calls is necessary to assure correct transmission
			 * completion with dfu-util
			 */
			if (dfu_manifest_poll() != DFU_MANIFEST_BUSY &&
			    ++i == DFU_DETACH_DRAIN_ITERATIONS)
				goto exit;
		}

		if (ctrlc() && dfu_manifest_poll() != DFU_MANIFEST_BUSY)
			goto exit;

		if (dfu_get_defer_flush()) {
			/*
			 * Call to usb_gadget_handle_interrupts() is necessary
			 * to act on ZLP OUT transaction from HOST PC after
			 * transmitting the whole file.
			 *
			 * If this ZLP OUT packet is NAK'ed, the HOST libusb
			 * function fails after timeout (by default it is set to
			 * 5 seconds). In such situation the dfu-util program
			 * exits with error message.
			 */
			usb_gadget_handle_interrupts(usbctrl_index);
			ret = dfu_flush(dfu_get_defer_flush(), NULL, 0, 0);
			dfu_set_defer_flush(NULL);
			if (ret) {
				pr_err("Deferred dfu_flush() failed!\n");
				if (dfu_manifest_poll() != DFU_MANIFEST_BUSY)
					goto exit;
				dfu_manifest_set_error(DFU_STATUS_errUNKNOWN);
				manifest_error_start = get_timer(0);
				manifest_error_reported = true;
			}
		}

#ifdef CONFIG_DFU_TIMEOUT
		unsigned long wait_time = dfu_get_timeout();

		if (wait_time) {
			unsigned long current_time = get_timer(start_time);

			if (current_time > wait_time) {
				debug("Inactivity timeout, abort DFU\n");
				if (dfu_manifest_poll() != DFU_MANIFEST_BUSY)
					goto exit;
			}
		}
#endif

		if (dfu_reinit_needed &&
		    dfu_manifest_poll() != DFU_MANIFEST_BUSY)
			goto exit;

		schedule();
		usb_gadget_handle_interrupts(usbctrl_index);
		dfu_manifest_step();

		/*
		 * Keep the gadget alive long enough for the host to observe
		 * dfuERROR after a deferred flush failure.
		 */
		if (manifest_error_reported &&
		    get_timer(manifest_error_start) >
		    DFU_MANIFEST_ERROR_GRACE_MS &&
		    dfu_manifest_poll() != DFU_MANIFEST_BUSY)
			goto exit;
	}
exit:
	g_dnl_unregister();
	usb_gadget_release(usbctrl_index);

	if (dfu_reset)
		do_reset(NULL, 0, 0, NULL);

	g_dnl_clear_detach();

	return ret;
}
