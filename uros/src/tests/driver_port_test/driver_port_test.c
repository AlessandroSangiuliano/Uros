/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * driver_port_test -- the driver's port, asked by a task that holds the master
 * port and no device (#964).
 *
 * A chora the HAL starts holds the driver's port where it held the master port:
 * the routines of device_master.defs a driver calls take it, each bound to the
 * caller's claim, and nothing else does.  This asks the kernel's half of that:
 *
 *   [1] the driver's port, asked on the master port, is a port of its own;
 *   [2] it is not given out on itself;
 *   [3] device_open() refuses it, where the master port opens the console;
 *   [4] device_claim_holder(), which no driver calls, refuses it, where the
 *       master port answers;
 *   [5] device_dma_faults() refuses on it a device the caller does not hold,
 *       where the master port answers;
 *   [6] device_intr_register() refuses on it a line that no claimed device
 *       raises -- the keyboard's line, were the keyboard's server late;
 *   [7] configuration space stays the claim's on it: a device the caller does
 *       not hold is refused, for want of the claim -- KERN_NO_ACCESS, and not
 *       KERN_INVALID_ARGUMENT, which is a port refused --, where the same
 *       routine told the HAL, which holds the bus, what the register has.
 *
 * What is refused on one port and answered on the other is the port, not the
 * routine.  [6] is not set beside the master port: there the line would be
 * taken, and kept by this task.  A HAL that does not say which lines are taken
 * is WRONG, since it is in this list and started before this program; a board
 * with no line to spare asks nothing (#1125).
 *
 * And the road a chora the HAL starts will take:
 *
 *   [8] a task this one made, given the drivers' bootstrap port, and this
 *       program's bytes from the bundle, loaded by exec_server as an image
 *       with the argument "child": a driver, as the HAL will make one;
 *   [9] a file load asked on exec_server's image port is refused;
 *  [10] an image load asked on exec_server's file port is refused -- an image
 *       load must never wait behind a file read.
 *
 * The child says, under "driver_port_test: child:", what it was given:
 *
 *   [1] a port in bootstrap_ports()'s device slot, and no host port;
 *   [2] not the master port: device_open() refuses it;
 *   [3] the driver's port: device_dma_faults() refuses on it a device the
 *       child does not hold, where any other port is no port of the device
 *       master's at all;
 *   [4] no power to give the drivers' port on: bootstrap refuses it.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/module_pool.h>		/* before <mach/bootstrap.h> */
#include <mach/bootstrap.h>		/* bootstrap_ports, bootstrap_load_program */
#include <stdio.h>
#include <string.h>
#include <device/device.h>		/* device_open, device_close */
#include <servers/netname_wait.h>
#include "hal_server.h"			/* struct hal_device_info */
#include "hal.h"			/* hal_list_devices */
#include "device_master.h"		/* device_driver_port, and the rest */
#include "exec_types.h"			/* EXEC_OK, EXEC_ERR_WRONG_PORT */
#include "exec.h"			/* exec_load, exec_load_image */

#define ARMS		10
#define LEGACY_LINES	16		/* IRQ_FORWARD_LINES */

static int		passed, asked;
static security_token_t	no_token;
static const char	*who = "driver_port_test";

static void
said(int arm, int ok, const char *what)
{
	asked++;
	if (ok)
		passed++;
	printf("%s: [%d] %s%s\n", who, arm, what, ok ? "" : " -- WRONG");
}

static void
not_asked(int arm, const char *why)
{
	printf("%s: [%d] NOT ASKED: %s\n", who, arm, why);
}

/*
 * What the HAL lists: a line from 3 to 15 that none of its devices raises, so
 * that no claimed device can, or -1 when it lists none or every line is taken;
 * and the vendor and the device that it read at 00:00.0, or 0.
 */
static kern_return_t
ask_the_hal(int *free_line, unsigned int *bridge)
{
	mach_port_t		hal = MACH_PORT_NULL;
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0, used = 0;
	kern_return_t		kr;
	int			line;

	*free_line = -1;
	*bridge = 0;
	kr = netname_wait(name_server_port, "hal", &hal);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = hal_list_devices(hal, &data, &cnt, &n);
	(void)mach_port_deallocate(mach_task_self(), hal);
	if (kr != KERN_SUCCESS)
		return kr;
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n; i++) {
		if (d[i].irq < LEGACY_LINES)
			used |= 1u << d[i].irq;
		if (d[i].bus == 0 && d[i].slot == 0 && d[i].func == 0)
			*bridge = d[i].vendor_device;
	}
	if (cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);
	for (line = 3; n != 0 && line < LEGACY_LINES; line++)
		if ((used & (1u << line)) == 0) {
			*free_line = line;
			break;
		}
	return KERN_SUCCESS;
}

/*
 * The child: loaded by bootstrap into a task its parent made, as a driver is,
 * and asking what it was given.
 */
static int
child(void)
{
	mach_port_t		hostp = MACH_PORT_NULL, devp = MACH_PORT_NULL;
	mach_port_t		wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t		security = MACH_PORT_NULL, dev = MACH_PORT_NULL;
	mach_port_t		t = MACH_PORT_NULL;
	natural_t		confined, count, lost, undrained;
	vm_address_t		address;
	kern_return_t		kr;
	char			line[160];

	who = "driver_port_test: child";
	printf("%s: started\n", who);

	/* [1] */
	kr = bootstrap_ports(bootstrap_port, &hostp, &devp, &wired, &paged,
			     &security);
	snprintf(line, sizeof line, "bootstrap_ports(): 0x%x, %s in the "
		 "device slot, %s in the host slot", kr,
		 MACH_PORT_VALID(devp) ? "a port" : "none",
		 MACH_PORT_VALID(hostp) ? "a port" : "none");
	said(1, kr == KERN_SUCCESS && MACH_PORT_VALID(devp) &&
	     !MACH_PORT_VALID(hostp), line);

	/* [2] */
	kr = device_open(devp, MACH_PORT_NULL, D_READ | D_WRITE, no_token,
			 (char *)"console", &dev);
	if (kr == KERN_SUCCESS) {
		(void)device_close(dev);
		(void)mach_port_deallocate(mach_task_self(), dev);
	}
	snprintf(line, sizeof line, "device_open(\"console\") on it: %s, "
		 "0x%x", kr == KERN_SUCCESS ? "opened" : "refused", kr);
	said(2, MACH_PORT_VALID(devp) && kr != KERN_SUCCESS, line);

	/* [3] */
	kr = device_dma_faults(devp, 0, &confined, &count, &address, &lost,
			       &undrained);
	snprintf(line, sizeof line, "device_dma_faults(00:00.0), no device of "
		 "its own, on it: 0x%x", kr);
	said(3, kr == KERN_NO_ACCESS, line);

	/* [4] */
	kr = bootstrap_drivers_port(bootstrap_port, &t);
	if (kr == KERN_SUCCESS)
		(void)mach_port_deallocate(mach_task_self(), t);
	snprintf(line, sizeof line, "bootstrap_drivers_port() asked by a "
		 "driver: %s, 0x%x", kr == KERN_SUCCESS ? "given" : "refused",
		 kr);
	said(4, kr == KERN_NO_ACCESS, line);

	printf("%s: %d of %d arms passed%s\n", who, passed, asked,
	       passed == asked ? "" : " -- WRONG");
	return 0;
}

int
main(int argc, char **argv)
{
	mach_port_t	hostp = MACH_PORT_NULL, master = MACH_PORT_NULL;
	mach_port_t	wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t	security = MACH_PORT_NULL;
	mach_port_t	drv = MACH_PORT_NULL, again = MACH_PORT_NULL;
	mach_port_t	dev = MACH_PORT_NULL, self = MACH_PORT_NULL;
	natural_t	held = 0, confined = 0, count = 0, lost = 0, undrained = 0;
	natural_t	value = 0;
	vm_address_t	address = 0;
	kern_return_t	kr, kr_m;
	char		line[200];
	unsigned int	bridge = 0;
	int		irq;

	if (argc > 1 && strcmp(argv[1], "child") == 0)
		return child();
	printf("driver_port_test: started\n");

	if (bootstrap_ports(bootstrap_port, &hostp, &master, &wired, &paged,
			    &security) != KERN_SUCCESS ||
	    !MACH_PORT_VALID(master)) {
		printf("driver_port_test: no master device port from bootstrap "
		       "-- WRONG, its line in bootstrap.conf is -D\n");
		printf("driver_port_test: 0 of %d arms passed -- WRONG\n",
		       ARMS);
		return 1;
	}

	/* [1] */
	kr = device_driver_port(master, &drv);
	snprintf(line, sizeof line, "the driver's port, asked on the master "
		 "port: 0x%x, %s", kr, kr != KERN_SUCCESS ? "none" :
		 drv == master ? "the master port itself" : "a port of its own");
	said(1, kr == KERN_SUCCESS && MACH_PORT_VALID(drv) && drv != master,
	     line);
	if (kr != KERN_SUCCESS || !MACH_PORT_VALID(drv) || drv == master) {
		printf("driver_port_test: %d of %d arms passed%s\n", passed,
		       ARMS, passed == ARMS ? "" : " -- WRONG");
		return 1;
	}

	/* [2] */
	kr = device_driver_port(drv, &again);
	snprintf(line, sizeof line, "the driver's port, asked on itself: %s, "
		 "0x%x", kr == KERN_SUCCESS ? "given" : "refused", kr);
	said(2, kr != KERN_SUCCESS, line);
	if (kr == KERN_SUCCESS)
		(void)mach_port_deallocate(mach_task_self(), again);

	/* [3] */
	kr = device_open(drv, MACH_PORT_NULL, D_READ | D_WRITE, no_token,
			 (char *)"console", &dev);
	if (kr == KERN_SUCCESS) {
		(void)device_close(dev);
		(void)mach_port_deallocate(mach_task_self(), dev);
		dev = MACH_PORT_NULL;
	}
	kr_m = device_open(master, MACH_PORT_NULL, D_READ | D_WRITE, no_token,
			   (char *)"console", &dev);
	if (kr_m == KERN_SUCCESS) {
		(void)device_close(dev);
		(void)mach_port_deallocate(mach_task_self(), dev);
	}
	snprintf(line, sizeof line, "device_open(\"console\") on the driver's "
		 "port: %s, 0x%x; on the master port: 0x%x",
		 kr == KERN_SUCCESS ? "opened" : "refused", kr, kr_m);
	if (kr_m != KERN_SUCCESS && kr != KERN_SUCCESS)
		not_asked(3, "the master port did not open the console either");
	else
		said(3, kr != KERN_SUCCESS && kr_m == KERN_SUCCESS, line);

	/* [4], [5]: 00:00.0, the host bridge, which no task claims. */
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &self) != KERN_SUCCESS ||
	    mach_port_insert_right(mach_task_self(), self, self,
				   MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
		printf("driver_port_test: no port of its own -- WRONG\n");
		printf("driver_port_test: %d of %d arms passed%s\n", passed,
		       ARMS, passed == ARMS ? "" : " -- WRONG");
		return 1;
	}
	kr = device_claim_holder(drv, 0, self, &held);
	kr_m = device_claim_holder(master, 0, self, &held);
	snprintf(line, sizeof line, "device_claim_holder(00:00.0), which no "
		 "driver calls, on the driver's port: %s, 0x%x; on the master "
		 "port: 0x%x", kr == KERN_SUCCESS ? "answered" : "refused", kr,
		 kr_m);
	if (kr_m != KERN_SUCCESS && kr != KERN_SUCCESS)
		not_asked(4, "the master port did not answer either");
	else
		said(4, kr != KERN_SUCCESS && kr_m == KERN_SUCCESS, line);

	kr = device_dma_faults(drv, 0, &confined, &count, &address, &lost,
			       &undrained);
	kr_m = device_dma_faults(master, 0, &confined, &count, &address,
				 &lost, &undrained);
	snprintf(line, sizeof line, "device_dma_faults(00:00.0), no device of "
		 "this task's, on the driver's port: %s, 0x%x; on the master "
		 "port: 0x%x", kr == KERN_SUCCESS ? "answered" : "refused", kr,
		 kr_m);
	if (kr_m != KERN_SUCCESS && kr != KERN_SUCCESS)
		not_asked(5, "the master port did not answer either");
	else
		said(5, kr == KERN_NO_ACCESS && kr_m == KERN_SUCCESS, line);

	/* [6] */
	kr = ask_the_hal(&irq, &bridge);
	if (kr != KERN_SUCCESS) {
		snprintf(line, sizeof line, "the HAL did not say which lines "
			 "its devices raise: 0x%x", kr);
		said(6, 0, line);
	} else if (irq < 0)
		not_asked(6, "the HAL lists no device, or every line from 3 "
			  "to 15 is a device's");
	else {
		kr = device_intr_register(drv, (unsigned int)irq, self,
					  MACH_MSG_TYPE_MAKE_SEND);
		snprintf(line, sizeof line, "device_intr_register(%d), a line "
			 "no device raises, on the driver's port: %s, 0x%x",
			 irq, kr == KERN_SUCCESS ? "taken" : "refused", kr);
		said(6, kr == KERN_NO_ACCESS, line);
		if (kr == KERN_SUCCESS)
			(void)device_intr_unregister(master,
						     (unsigned int)irq);
	}

	/* [7] */
	kr = device_pci_config_read(drv, 0, 0, 0, 0, &value);
	snprintf(line, sizeof line, "device_pci_config_read(00:00.0, 0), no "
		 "device of this task's, on the driver's port: %s, 0x%x; the "
		 "HAL, which holds the bus, read 0x%08x there",
		 kr == KERN_SUCCESS ? "answered" : "refused", kr, bridge);
	if (kr == KERN_NO_ACCESS && bridge == 0)
		not_asked(7, "the HAL lists nothing at 00:00.0 to read");
	else
		said(7, kr == KERN_NO_ACCESS, line);

	/* [8], [9], [10] */
	{
		/* NUL-separated, an empty string last (exec_types.h) */
		static const char	argv_blob[] = "driver_port_test\0child\0";
		static const char	envp_blob[] = "";
		mach_port_t		t = MACH_PORT_NULL, drivers = MACH_PORT_NULL;
		mach_port_t		image_port = MACH_PORT_NULL;
		mach_port_t		file_port = MACH_PORT_NULL;
		mach_port_t		thread = MACH_PORT_NULL;
		vm_offset_t		image = 0;
		mach_msg_type_number_t	image_len = 0;
		module_name_t		prog;
		exec_path_t		path;
		int			rc = EXEC_OK;

		strcpy(prog, "driver_port_test");
		kr = bootstrap_drivers_port(bootstrap_port, &drivers);
		if (kr == KERN_SUCCESS)
			kr = bootstrap_get_program(bootstrap_port, prog, &image,
						   &image_len);
		if (kr == KERN_SUCCESS)
			kr = netname_wait(name_server_port, "exec_image",
					  &image_port);
		if (kr == KERN_SUCCESS)
			kr = task_create(mach_task_self(), NULL, 0, FALSE, &t);
		if (kr == KERN_SUCCESS)
			kr = task_set_bootstrap_port(t, drivers);
		if (kr == KERN_SUCCESS)
			kr = exec_load_image(image_port, t, MACH_PORT_NULL,
					     (pointer_t)image, image_len,
					     (pointer_t)0, 0,
					     (pointer_t)argv_blob,
					     sizeof argv_blob,
					     (pointer_t)envp_blob,
					     sizeof envp_blob, &thread, &rc);
		if (kr == KERN_SUCCESS && rc == EXEC_OK)
			kr = thread_resume(thread);
		snprintf(line, sizeof line, "a task of this one's, the drivers' "
			 "bootstrap port, its %u bytes from the bundle, loaded "
			 "by exec_server as an image: 0x%x, %d",
			 (unsigned)image_len, kr, rc);
		said(8, kr == KERN_SUCCESS && rc == EXEC_OK, line);
		if ((kr != KERN_SUCCESS || rc != EXEC_OK) &&
		    t != MACH_PORT_NULL)
			(void)task_terminate(t);
		if (t != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), t);
		if (thread != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), thread);

		/* [9] */
		t = thread = MACH_PORT_NULL;
		rc = EXEC_OK;
		strcpy(path, "/sbin/driver_port_test");
		kr = image_port == MACH_PORT_NULL ? KERN_FAILURE :
		     task_create(mach_task_self(), NULL, 0, FALSE, &t);
		if (kr == KERN_SUCCESS)
			kr = exec_load(image_port, t, MACH_PORT_NULL, path,
				       (pointer_t)argv_blob, sizeof argv_blob,
				       (pointer_t)envp_blob, sizeof envp_blob,
				       &thread, &rc);
		snprintf(line, sizeof line, "a file load asked on exec_server's "
			 "image port: 0x%x, %d", kr, rc);
		said(9, kr == KERN_SUCCESS && rc == EXEC_ERR_WRONG_PORT, line);
		if (t != MACH_PORT_NULL) {
			(void)task_terminate(t);
			(void)mach_port_deallocate(mach_task_self(), t);
		}
		if (thread != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), thread);

		/* [10] */
		t = thread = MACH_PORT_NULL;
		rc = EXEC_OK;
		kr = image == 0 ? KERN_FAILURE :
		     netname_wait(name_server_port, "exec_server", &file_port);
		if (kr == KERN_SUCCESS)
			kr = task_create(mach_task_self(), NULL, 0, FALSE, &t);
		if (kr == KERN_SUCCESS)
			kr = exec_load_image(file_port, t, MACH_PORT_NULL,
					     (pointer_t)image, image_len,
					     (pointer_t)0, 0,
					     (pointer_t)argv_blob,
					     sizeof argv_blob,
					     (pointer_t)envp_blob,
					     sizeof envp_blob, &thread, &rc);
		snprintf(line, sizeof line, "an image load asked on "
			 "exec_server's file port: 0x%x, %d", kr, rc);
		said(10, kr == KERN_SUCCESS && rc == EXEC_ERR_WRONG_PORT, line);
		if (t != MACH_PORT_NULL) {
			(void)task_terminate(t);
			(void)mach_port_deallocate(mach_task_self(), t);
		}
		if (thread != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), thread);

		if (image != 0)
			(void)vm_deallocate(mach_task_self(), image, image_len);
		if (drivers != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), drivers);
		if (image_port != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(),
						   image_port);
		if (file_port != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), file_port);
	}

	printf("driver_port_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
	return 0;
}
