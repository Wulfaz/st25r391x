/* SPDX-License-Identifier: GPL-2.0+ WITH Linux-syscall-note */
/*
 * ST25R3916/7 NFC Reader Driver
 *
 * Copyright (C) 2020-2022 Paul Guyot <pguyot@kallisys.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>

/* Timer API renames: timer_delete_sync() (6.2, del_timer_sync() removed in
 * 6.15) and timer_container_of() (6.16, replaces from_timer()). */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 2, 0)
#define timer_delete_sync(timer) del_timer_sync(timer)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 16, 0)
#define timer_container_of(var, callback_timer, timer_fieldname) \
	from_timer(var, callback_timer, timer_fieldname)
#endif
#include <linux/platform_device.h>
#include <linux/of_device.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/interrupt.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/poll.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/circ_buf.h>
#if __has_include (<linux/stdarg.h>)
#	include <linux/stdarg.h>
#else
#	include <stdarg.h>
#endif

#include <linux/version.h>

#include "st25r391x.h"

#include "st25r391x_commands.h"
#include "st25r391x_common.h"
#include "st25r391x_dev.h"
#include "st25r391x_i2c.h"
#include "st25r391x_interrupts.h"
#include "st25r391x_nfca.h"
#include "st25r391x_nfcb.h"
#include "st25r391x_nfcf.h"
#include "st25r391x_registers.h"
#include "st25r391x_st25tb.h"

#include "nfc.h"

// ========================================================================== //
// PROTOCOL
// ========================================================================== //

#define CHIP_MODEL_IDENTITY "ST25R3916/7"

// ========================================================================== //
// Definitions and data structures
// ========================================================================== //

// Definitions

#define DRV_NAME "st25r391x"
#define DEVICE_NAME "nfc"

// Polling interval
#define POLLING_TIMEOUT_SECS_DIV 100

// Prototypes

static void st25r391x_polling_timer_cb(struct timer_list *t);
static void stop_polling_timer(struct st25r391x_i2c_data *priv);
static void restart_polling_timer(struct st25r391x_i2c_data *priv);

static int st25r391x_open(struct inode *inode, struct file *file);
static int st25r391x_release(struct inode *inode, struct file *file);
static ssize_t st25r391x_read(struct file *file, char __user *buffer,
			      size_t len, loff_t *offset);
static __poll_t st25r391x_poll(struct file *file, poll_table *wait);
static long st25r391x_unlocked_ioctl(struct file *file, unsigned int,
				     unsigned long);

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
static int st25r391x_i2c_probe(struct i2c_client *i2c,
			       const struct i2c_device_id *id);
#else
static int st25r391x_i2c_probe(struct i2c_client *i2c);
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(6,1,0)
static int st25r391x_i2c_remove(struct i2c_client *client);
#else
static void st25r391x_i2c_remove(struct i2c_client *client);
#endif

// ========================================================================== //
// Polling code
// ========================================================================== //

// Whether the timer may schedule the polling work, and the work re-arm the
// timer: the device is opened and the reader is not gone.
static bool st25r391x_polling_enabled(struct st25r391x_i2c_data *priv)
{
	return READ_ONCE(priv->polling) && !READ_ONCE(priv->gone);
}

static void st25r391x_transition_to_idle(struct st25r391x_i2c_data *priv)
{
	struct nfc_message_header idle_response_header;

	if (priv->field_on) {
		(void)st25r391x_turn_field_off(priv);
	}

	priv->mode = mode_idle;
	idle_response_header.message_type =
		NFC_IDLE_MODE_ACKNOWLEDGE_MESSAGE_TYPE;
	idle_response_header.payload_length = 0;
	st25r391x_write_to_device(priv, (const u8 *)&idle_response_header,
				  sizeof(idle_response_header));
	stop_polling_timer(priv);
}

void st25r391x_process_selected_tag(
	struct st25r391x_i2c_data *priv,
	const struct nfc_detected_tag_message_payload *tag_payload, u8 cid)
{
	u16 payload_len;
	const u8 *uid;
	u8 uid_len;
	struct nfc_message_header detected_tag_message_header;
	int select_tag = priv->mode == mode_select ||
			 priv->mode_params.discover.flags &
				 NFC_DISCOVER_FLAGS_SELECT;

	switch (tag_payload->tag_type) {
	case NFC_TAG_TYPE_ISO14443A:
	case NFC_TAG_TYPE_ISO14443A_T2T:
	case NFC_TAG_TYPE_MIFARE_CLASSIC:
	case NFC_TAG_TYPE_ISO14443A_NFCDEP:
		uid = tag_payload->tag_info.iso14443a.uid;
		uid_len = tag_payload->tag_info.iso14443a.uid_len;
		payload_len = sizeof(tag_payload->tag_type) +
			      sizeof(tag_payload->tag_info.iso14443a) -
			      sizeof(tag_payload->tag_info.iso14443a.uid) +
			      tag_payload->tag_info.iso14443a.uid_len;
		break;

	case NFC_TAG_TYPE_ISO14443A_T4T:
	case NFC_TAG_TYPE_ISO14443A_T4T_NFCDEP:
		uid = tag_payload->tag_info.iso14443a4.uid;
		uid_len = tag_payload->tag_info.iso14443a4.uid_len;
		payload_len = sizeof(tag_payload->tag_type) +
			      sizeof(tag_payload->tag_info.iso14443a4) -
			      sizeof(tag_payload->tag_info.iso14443a4.ats) +
			      tag_payload->tag_info.iso14443a4.ats_len;
		break;

	case NFC_TAG_TYPE_ISO14443B:
		uid = tag_payload->tag_info.iso14443b.pupi;
		uid_len = sizeof(tag_payload->tag_info.iso14443b.pupi);
		payload_len = sizeof(tag_payload->tag_type) +
			      sizeof(tag_payload->tag_info.iso14443b);
		break;

	case NFC_TAG_TYPE_ST25TB:
		uid = tag_payload->tag_info.st25tb.uid;
		uid_len = sizeof(tag_payload->tag_info.st25tb.uid);
		payload_len = sizeof(tag_payload->tag_type) +
			      sizeof(tag_payload->tag_info.st25tb);
		break;
	}

	detected_tag_message_header.message_type =
		select_tag ? NFC_SELECTED_TAG_MESSAGE_TYPE :
				   NFC_DETECTED_TAG_MESSAGE_TYPE;
	detected_tag_message_header.payload_length = payload_len;
	st25r391x_write_to_device(priv,
				  (const u8 *)&detected_tag_message_header,
				  sizeof(detected_tag_message_header));
	st25r391x_write_to_device(priv, (const u8 *)tag_payload, payload_len);

	if (select_tag) {
		priv->mode = mode_selected;
		priv->mode_params.selected.tag_id.tag_type =
			tag_payload->tag_type;
		priv->mode_params.selected.tag_id.cid = cid;
		priv->mode_params.selected.tag_id.uid_len = uid_len;
		memcpy((void *)priv->mode_params.selected.tag_id.uid, uid,
		       uid_len);
		memset(priv->mode_params.selected.tag_id.uid + uid_len, 0,
		       sizeof(priv->mode_params.selected.tag_id.uid) - uid_len);
		stop_polling_timer(priv);
	} else {
		if (priv->mode_params.discover.device_count > 0) {
			priv->mode_params.discover.device_count--;
			if (priv->mode_params.discover.device_count == 0) {
				st25r391x_transition_to_idle(priv);
			}
		}
	}
}

/**
 * Perform discovery polling.
 */
static void st25r391x_do_discover(struct st25r391x_i2c_data *priv)
{
	if (st25r391x_turn_field_on(priv) < 0)
		return;

	// Technology depends on the current mode.
	if (priv->mode == mode_discover &&
	    priv->mode_params.discover.protocols &
		    (NFC_TAG_PROTOCOL_ISO14443A |
		     NFC_TAG_PROTOCOL_ISO14443A_T2T |
		     NFC_TAG_PROTOCOL_MIFARE_CLASSIC |
		     NFC_TAG_PROTOCOL_ISO14443A_NFCDEP |
		     NFC_TAG_PROTOCOL_ISO14443A4 |
		     NFC_TAG_PROTOCOL_ISO14443A_T4T |
		     NFC_TAG_PROTOCOL_ISO14443A_T4T_NFCDEP)) {
		st25r391x_nfca_discover(priv);
	}

	// retest mode as discover may transition to idle/selected
	if (priv->mode == mode_discover &&
	    priv->mode_params.discover.protocols &
		    (NFC_TAG_PROTOCOL_ISO14443B)) {
		// Passive poll NFC-B
		st25r391x_nfcb_discover(priv);
	}

	if (priv->mode == mode_discover &&
	    priv->mode_params.discover.protocols & (NFC_TAG_PROTOCOL_ST25TB)) {
		// Passive poll ST25TB
		st25r391x_st25tb_discover(priv);
	}

	if (priv->mode == mode_discover &&
	    priv->mode_params.discover.protocols &
		    (NFC_TAG_PROTOCOL_NFCF | NFC_TAG_PROTOCOL_NFCF_NFCDEP)) {
		// Passive poll ST25TB
		st25r391x_nfcf_discover(priv);
	}
}

/**
 * Perform select polling.
 */
static void st25r391x_do_select(struct st25r391x_i2c_data *priv)
{
	if (st25r391x_turn_field_on(priv) < 0)
		return;

	// Technology depends on the current mode.
	if (priv->mode_params.select.tag_id.tag_type >=
		    NFC_TAG_TYPE_ISO14443A &&
	    priv->mode_params.select.tag_id.tag_type <=
		    NFC_TAG_TYPE_ISO14443A_T4T_NFCDEP) {
		st25r391x_nfca_select(priv);
	} else if (priv->mode_params.select.tag_id.tag_type ==
		   NFC_TAG_TYPE_ISO14443B) {
		st25r391x_nfcb_select(priv);
	} else if (priv->mode_params.select.tag_id.tag_type ==
		   NFC_TAG_TYPE_ST25TB) {
		st25r391x_st25tb_select(priv);
	}
}

/**
 * Perform transceive polling.
 */
static void st25r391x_do_transceive_frame(struct st25r391x_i2c_data *priv)
{
	struct nfc_message_header response_message_header;
	struct nfc_message_transceive_frame_response_payload payload;
	struct i2c_client *i2c = priv->i2c;
	struct st25r391x_interrupts *ints = &priv->ints;
	u8 result_flags = priv->mode_params.transceive_frame.flags &
			  (NFC_TRANSCEIVE_FLAGS_NOCRC_RX |
			   NFC_TRANSCEIVE_RESPONSE_FLAGS_NOPAR_RX |
			   NFC_TRANSCEIVE_FLAGS_BITS);
	u16 rx_data_count = 0;
	u16 payload_len;
	s32 result;

	memset(&payload, 0, sizeof(payload));
	result = st25r391x_transceive_frame(
		i2c, ints, priv->mode_params.transceive_frame.tx_data,
		priv->mode_params.transceive_frame.tx_count, payload.rx_data,
		sizeof(payload.rx_data),
		priv->mode_params.transceive_frame.flags,
		priv->mode_params.transceive_frame.rx_timeout);
	if (result == 0 && priv->mode_params.transceive_frame.flags &
				   NFC_TRANSCEIVE_FLAGS_TIMEOUT) {
		result_flags |= NFC_TRANSCEIVE_RESPONSE_FLAGS_TIMEOUT;
	} else if (result > 0) {
		if (result_flags & NFC_TRANSCEIVE_RESPONSE_FLAGS_BITS) {
			rx_data_count = result >> 3;
			if (result & 0x07) {
				rx_data_count++;
			}
		} else {
			rx_data_count = result;
		}
	}

	payload_len =
		rx_data_count +
		offsetof(struct nfc_message_transceive_frame_response_payload,
			 rx_data);
	response_message_header.message_type =
		NFC_TRANSCEIVE_FRAME_RESPONSE_MESSAGE_TYPE;
	response_message_header.payload_length = payload_len;
	st25r391x_write_to_device(priv, (const u8 *)&response_message_header,
				  sizeof(response_message_header));

	if (result >= 0) {
		payload.flags = result_flags;
		payload.rx_count = result;
		st25r391x_write_to_device(priv, (const u8 *)&payload,
					  payload_len);

		// tag_id is common between selected and transceive_frame params.
		priv->mode = mode_selected;
	} else {
		payload.flags = NFC_TRANSCEIVE_RESPONSE_FLAGS_ERROR;
		st25r391x_write_to_device(priv, (const u8 *)&payload,
					  payload_len);

		st25r391x_transition_to_idle(priv);
	}
}

/**
 * Perform polling. Common with discovery and select modes.
 */
static void st25r391x_do_poll(struct work_struct *work)
{
	struct st25r391x_i2c_data *priv =
		container_of(work, struct st25r391x_i2c_data, polling_work);

	mutex_lock(&priv->command_lock);
	if (priv->mode == mode_idle) {
		mutex_unlock(&priv->command_lock);
		return;
	}

	if (priv->mode == mode_discover) {
		st25r391x_do_discover(priv);
	} else if (priv->mode == mode_select) {
		st25r391x_do_select(priv);
	} else if (priv->mode == mode_transceive_frame) {
		st25r391x_do_transceive_frame(priv);
	}

	// Still under command_lock: write() and release() change the mode and
	// turn the field off under it. The timer callback takes no lock, so
	// re-arming the timer here cannot deadlock with it.
	if (priv->field_on &&
	    (priv->mode == mode_idle || priv->mode == mode_select ||
	     priv->mode == mode_discover)) {
		(void)st25r391x_turn_field_off(priv);
	}

	if ((priv->mode == mode_discover || priv->mode == mode_select) &&
	    st25r391x_polling_enabled(priv)) {
		restart_polling_timer(priv);
	}

	WRITE_ONCE(priv->running_command, false); // unlock mode & params
	wake_up_interruptible(&priv->write_wq);
	mutex_unlock(&priv->command_lock);
}

static void st25r391x_polling_timer_cb(struct timer_list *t)
{
	struct st25r391x_i2c_data *priv = timer_container_of(priv, t, polling_timer);
	if (st25r391x_polling_enabled(priv)) {
		schedule_work(&priv->polling_work);
	}
}

static void restart_polling_timer(struct st25r391x_i2c_data *priv)
{
	timer_delete_sync(&priv->polling_timer);
	mod_timer(&priv->polling_timer,
		  jiffies + HZ / POLLING_TIMEOUT_SECS_DIV);
}

static void stop_polling_timer(struct st25r391x_i2c_data *priv)
{
	timer_delete_sync(&priv->polling_timer);
}

// Waits until neither the timer nor the work runs or is pending. Callers
// first make st25r391x_polling_enabled() false: the timer callback then no
// longer schedules the work, but a work already running may still re-arm
// the timer once, hence the second timer_delete_sync() after
// cancel_work_sync().
static void stop_polling(struct st25r391x_i2c_data *priv)
{
	timer_delete_sync(&priv->polling_timer);
	cancel_work_sync(&priv->polling_work);
	timer_delete_sync(&priv->polling_timer);
}

static void trigger_polling_work(struct st25r391x_i2c_data *priv)
{
	timer_delete_sync(&priv->polling_timer);
	if (st25r391x_polling_enabled(priv)) {
		schedule_work(&priv->polling_work);
	}
}

// ========================================================================== //
// File operations & commands
// ========================================================================== //

static int st25r391x_open(struct inode *inode, struct file *file)
{
	struct st25r391x_i2c_data *priv;
	priv = container_of(inode->i_cdev, struct st25r391x_i2c_data, cdev);

	if (mutex_lock_interruptible(&priv->open_lock))
		return -ERESTARTSYS;
	// The device node is gone with the reader, but an inode opened before
	// still leads here.
	if (priv->gone) {
		mutex_unlock(&priv->open_lock);
		return -ENODEV;
	}
	if (priv->opened) {
		mutex_unlock(&priv->open_lock);
		return -EBUSY;
	}
	priv->opened = true;
	file->private_data = priv;
	// The polling is stopped (never started, or stopped by release()).
	mutex_lock(&priv->command_lock);
	priv->running_command = false;
	priv->write_offset = 0;
	priv->read_buffer_head = 0;
	priv->read_buffer_tail = 0;
	priv->mode = mode_idle;
	mutex_unlock(&priv->command_lock);
	WRITE_ONCE(priv->polling, true);
	mutex_unlock(&priv->open_lock);

	return 0;
}

// The last close of the file: no read(), write() or poll() runs on it.
static int st25r391x_release(struct inode *inode, struct file *file)
{
	struct st25r391x_i2c_data *priv = file->private_data;

	mutex_lock(&priv->open_lock);
	WRITE_ONCE(priv->polling, false); // the timer no longer schedules the work
	// Once the reader is gone, remove() stopped the polling and turned the
	// field off; the I2C client may be freed.
	if (!priv->gone) {
		mutex_lock(&priv->command_lock);
		priv->mode = mode_idle;
		mutex_unlock(&priv->command_lock);
		stop_polling(priv);

		// Do not leave the RF field on when the client goes away.
		mutex_lock(&priv->command_lock);
		if (priv->field_on)
			(void)st25r391x_turn_field_off(priv);
		mutex_unlock(&priv->command_lock);
	}
	// Only now may an open() reset the state: no work runs any more.
	priv->opened = false;
	mutex_unlock(&priv->open_lock);

	return 0;
}

static ssize_t st25r391x_read(struct file *file, char __user *buffer,
			      size_t len, loff_t *ppos)
{
	struct st25r391x_i2c_data *priv =
		(struct st25r391x_i2c_data *)file->private_data;
	ssize_t read_count = 0;

	if (len == 0)
		return 0;
	// read_lock makes readers (dup'ed descriptors) take turns: the one
	// holding it waits for data, then copies. Sleeping is allowed under a
	// mutex, and no other reader can empty the buffer meanwhile (a reader
	// woken for nothing used to return 0, an end of file).
	if (mutex_lock_interruptible(&priv->read_lock))
		return -ERESTARTSYS;
	if (wait_event_interruptible(priv->read_wq,
				     smp_load_acquire(&priv->read_buffer_head) !=
						     READ_ONCE(priv->read_buffer_tail) ||
					     READ_ONCE(priv->gone))) {
		mutex_unlock(&priv->read_lock);
		return -ERESTARTSYS;
	}
	if (READ_ONCE(priv->gone)) {
		mutex_unlock(&priv->read_lock);
		return -ENODEV;
	}
	// Copy up to the end of the buffer, then from its start.
	while (len > 0) {
		/* Read index before reading contents at that index. */
		unsigned long head = smp_load_acquire(&priv->read_buffer_head);
		unsigned long tail = priv->read_buffer_tail;
		size_t count = CIRC_CNT_TO_END(head, tail, CIRCULAR_BUFFER_SIZE);
		if (count == 0)
			break;
		if (count > len)
			count = len;
		// On a fault, the bytes already copied are returned.
		if (copy_to_user(buffer, &priv->read_buffer[tail], count)) {
			if (read_count == 0)
				read_count = -EFAULT;
			break;
		}
		buffer += count;
		read_count += count;
		len -= count;
		/* Finish reading contents before incrementing tail. */
		smp_store_release(&priv->read_buffer_tail,
				  (tail + count) & (CIRCULAR_BUFFER_SIZE - 1));
	}
	mutex_unlock(&priv->read_lock);
	if (read_count > 0) {
		*ppos += read_count;
	}
	return read_count;
}

/* Answers a transceive request with an error and no data. */
static void st25r391x_send_transceive_error(struct st25r391x_i2c_data *priv)
{
	struct nfc_message_header header;
	struct nfc_message_transceive_frame_response_payload payload;
	u16 len = offsetof(struct nfc_message_transceive_frame_response_payload,
			   rx_data);

	memset(&payload, 0, len);
	payload.flags = NFC_TRANSCEIVE_RESPONSE_FLAGS_ERROR;
	header.message_type = NFC_TRANSCEIVE_FRAME_RESPONSE_MESSAGE_TYPE;
	header.payload_length = len;
	st25r391x_write_to_device(priv, (const u8 *)&header, sizeof(header));
	st25r391x_write_to_device(priv, (const u8 *)&payload, len);
}

static void st25r391x_write_process_packet(struct st25r391x_i2c_data *priv,
					   u16 payload_len)
{
	uint8_t message_type =
		((struct nfc_message_header *)priv->write_buffer)->message_type;
	switch (message_type) {
	case NFC_IDENTIFY_REQUEST_MESSAGE_TYPE: {
		size_t identity_payload_len = sizeof(CHIP_MODEL_IDENTITY) - 1;
		struct nfc_message_header identity_response_header;
		identity_response_header.message_type =
			NFC_IDENTIFY_RESPONSE_MESSAGE_TYPE;
		identity_response_header.payload_length = identity_payload_len;
		st25r391x_write_to_device(priv,
					  (const u8 *)&identity_response_header,
					  sizeof(identity_response_header));
		st25r391x_write_to_device(priv, CHIP_MODEL_IDENTITY,
					  identity_payload_len);
		break;
	}

	case NFC_IDLE_MODE_REQUEST_MESSAGE_TYPE: {
		if (priv->mode != mode_idle) {
			st25r391x_transition_to_idle(priv);
		}
		break;
	}

	case NFC_DISCOVER_MODE_REQUEST_MESSAGE_TYPE: {
		const struct nfc_discover_mode_request_message_payload *payload =
			(const struct nfc_discover_mode_request_message_payload
				 *)(priv->write_buffer +
				    sizeof(struct nfc_message_header));
		// Clients send the fields without the trailing padding.
		if (payload_len <
		    offsetofend(struct nfc_discover_mode_request_message_payload,
				flags)) {
			dev_err(&priv->dev,
				"NFC_DISCOVER_MODE_REQUEST_MESSAGE_TYPE: payload too short (%d bytes)\n",
				payload_len);
			break;
		}
		priv->mode_params.discover.protocols = payload->protocols;
		priv->mode_params.discover.polling_period =
			payload->polling_period;
		priv->mode_params.discover.device_count = payload->device_count;
		priv->mode_params.discover.max_bitrate = payload->max_bitrate;
		priv->mode_params.discover.flags = payload->flags;
		if (priv->mode != mode_discover) {
			priv->mode = mode_discover;
			trigger_polling_work(priv);
		}
		break;
	}

	case NFC_SELECT_TAG_MESSAGE_TYPE: {
		const struct nfc_select_tag_message_payload *payload =
			(const struct nfc_select_tag_message_payload
				 *)(priv->write_buffer +
				    sizeof(struct nfc_message_header));
		u16 id_len = payload_len > 0 ? payload_len - 1 : 0;
		if (payload_len < 1) {
			dev_err(&priv->dev,
				"NFC_SELECT_TAG_MESSAGE_TYPE: empty payload\n");
			break;
		}
		if (payload->tag_type >= NFC_TAG_TYPE_ISO14443A &&
		    payload->tag_type <= NFC_TAG_TYPE_ISO14443A_T4T_NFCDEP) {
			if (id_len < 1 ||
			    payload->tag_id.iso14443a.uid_len >
				    sizeof(payload->tag_id.iso14443a.uid) ||
			    id_len < 1 + payload->tag_id.iso14443a.uid_len) {
				dev_err(&priv->dev,
					"NFC_SELECT_TAG_MESSAGE_TYPE: bad ISO 14443-A uid\n");
				break;
			}
		} else if ((payload->tag_type == NFC_TAG_TYPE_ISO14443B &&
			    id_len < sizeof(payload->tag_id.iso14443b)) ||
			   (payload->tag_type == NFC_TAG_TYPE_ST25TB &&
			    id_len < sizeof(payload->tag_id.st25tb))) {
			dev_err(&priv->dev,
				"NFC_SELECT_TAG_MESSAGE_TYPE: payload too short (%d bytes)\n",
				payload_len);
			break;
		}
		memset(&priv->mode_params.select, 0,
		       sizeof(priv->mode_params.select));
		priv->mode_params.select.tag_id.tag_type = payload->tag_type;
		if (payload->tag_type >= NFC_TAG_TYPE_ISO14443A &&
		    payload->tag_type <= NFC_TAG_TYPE_ISO14443A_T4T_NFCDEP) {
			priv->mode_params.select.tag_id.uid_len =
				payload->tag_id.iso14443a.uid_len;
			memcpy(priv->mode_params.select.tag_id.uid,
			       (const void *)payload->tag_id.iso14443a.uid,
			       payload->tag_id.iso14443a.uid_len);
		} else if (payload->tag_type == NFC_TAG_TYPE_ISO14443B) {
			priv->mode_params.select.tag_id.uid_len =
				sizeof(payload->tag_id.iso14443b.pupi);
			memcpy(priv->mode_params.select.tag_id.uid,
			       (const void *)payload->tag_id.iso14443b.pupi,
			       sizeof(payload->tag_id.iso14443b.pupi));
		} else if (payload->tag_type == NFC_TAG_TYPE_ST25TB) {
			priv->mode_params.select.tag_id.uid_len =
				sizeof(payload->tag_id.st25tb.uid);
			memcpy(priv->mode_params.select.tag_id.uid,
			       (const void *)payload->tag_id.st25tb.uid,
			       sizeof(payload->tag_id.st25tb.uid));
		} else {
			dev_err(&priv->dev,
				"NFC_SELECT_TAG_MESSAGE_TYPE: unexpected tag type %d\n",
				payload->tag_type);
			break;
		}
		if (priv->mode != mode_select) {
			priv->mode = mode_select;
			trigger_polling_work(priv);
		}
		break;
	}

	case NFC_TRANSCEIVE_FRAME_REQUEST_MESSAGE_TYPE: {
		const struct nfc_transceive_frame_request_message_payload
			*payload;
		if (priv->mode != mode_selected) {
			dev_err(&priv->dev,
				"NFC_TRANSCEIVE_FRAME_REQUEST_MESSAGE_TYPE: unexpected message, tag must be selected first (mode=%d)\n",
				priv->mode);
			st25r391x_send_transceive_error(priv);

			if (priv->mode != mode_idle) {
				st25r391x_transition_to_idle(priv);
			}
			break;
		}
		payload =
			(const struct nfc_transceive_frame_request_message_payload
				 *)(priv->write_buffer +
				    sizeof(struct nfc_message_header));
		{
			size_t header_len = offsetof(
				struct nfc_transceive_frame_request_message_payload,
				tx_data);
			size_t data_len = payload_len >= header_len ?
						  payload_len - header_len :
						  0;
			size_t tx_bytes =
				(payload->flags & NFC_TRANSCEIVE_FLAGS_BITS) ?
					((size_t)payload->tx_count + 7) / 8 :
					payload->tx_count;
			if (payload_len < header_len ||
			    data_len > sizeof(payload->tx_data) ||
			    tx_bytes > data_len) {
				dev_err(&priv->dev,
					"NFC_TRANSCEIVE_FRAME_REQUEST_MESSAGE_TYPE: bad length (payload %d, tx_count %d)\n",
					payload_len, payload->tx_count);
				st25r391x_send_transceive_error(priv);
				break;
			}
		}
		// tag_id is common between selected and transceive_frame params
		priv->mode_params.transceive_frame.tx_count = payload->tx_count;
		priv->mode_params.transceive_frame.flags = payload->flags;
		priv->mode_params.transceive_frame.rx_timeout =
			payload->rx_timeout;
		memcpy((void *)priv->mode_params.transceive_frame.tx_data,
		       priv->write_buffer + sizeof(struct nfc_message_header) +
			       offsetof(
				       struct nfc_transceive_frame_request_message_payload,
				       tx_data),
		       payload_len -
			       offsetof(
				       struct nfc_transceive_frame_request_message_payload,
				       tx_data));
		priv->mode = mode_transceive_frame;
		trigger_polling_work(priv);
		// Block further messages until this one is executed.
		WRITE_ONCE(priv->running_command, true);
		break;
	}
	}
}

static int st25r391x_write_bytes(struct st25r391x_i2c_data *priv,
				 const char __user *buffer, size_t buffer_len,
				 size_t count)
{
	size_t actual = count > buffer_len ? buffer_len : count;
	if (copy_from_user(priv->write_buffer + priv->write_offset, buffer,
			   actual))
		return -EFAULT;
	priv->write_offset += actual;
	return actual;
}

static ssize_t st25r391x_write(struct file *file, const char __user *buffer,
			       size_t len, loff_t *ppos)
{
	struct st25r391x_i2c_data *priv =
		(struct st25r391x_i2c_data *)file->private_data;
	int written_count = 0;
	if (len == 0) {
		return 0;
	}
	// Wait for the running command without holding command_lock: the
	// polling work needs it to finish the command.
	for (;;) {
		if (mutex_lock_interruptible(&priv->command_lock))
			return -ERESTARTSYS;
		// remove() sets gone under command_lock: if it is not set, the
		// work this message may schedule is stopped by remove().
		if (priv->gone) {
			mutex_unlock(&priv->command_lock);
			return -ENODEV;
		}
		if (!priv->running_command)
			break;
		mutex_unlock(&priv->command_lock);
		if (wait_event_interruptible(
			    priv->write_wq,
			    !READ_ONCE(priv->running_command) ||
				    READ_ONCE(priv->gone)))
			return -ERESTARTSYS;
	}
	do {
		u16 payload_len = 0;
		if (priv->write_offset < sizeof(struct nfc_message_header)) {
			written_count = st25r391x_write_bytes(
				priv, buffer, len,
				sizeof(struct nfc_message_header) -
					priv->write_offset);
			if (written_count < 0)
				break;
			len -= written_count;
			buffer += written_count;
		}
		payload_len = ((struct nfc_message_header *)priv->write_buffer)
				      ->payload_length;
		if (priv->write_offset >= sizeof(struct nfc_message_header) &&
		    payload_len > MAX_PACKET_SIZE -
					  sizeof(struct nfc_message_header)) {
			priv->write_offset = 0;
			written_count = -EMSGSIZE;
			break;
		}
		if (priv->write_offset <
		    payload_len + sizeof(struct nfc_message_header)) {
			int payload_written_count = st25r391x_write_bytes(
				priv, buffer, len,
				sizeof(struct nfc_message_header) +
					payload_len - priv->write_offset);
			if (payload_written_count < 0)
				break;
			written_count += payload_written_count;
			len -= payload_written_count;
			buffer += payload_written_count;
		}
		if (priv->write_offset ==
		    payload_len + sizeof(struct nfc_message_header)) {
			st25r391x_write_process_packet(priv, payload_len);
			priv->write_offset = 0;
		}
	} while (0);
	mutex_unlock(&priv->command_lock);
	if (written_count > 0) {
		*ppos += written_count;
	}
	return written_count;
}

static __poll_t st25r391x_poll(struct file *file, poll_table *wait)
{
	struct st25r391x_i2c_data *priv =
		(struct st25r391x_i2c_data *)file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &priv->read_wq, wait);
	poll_wait(file, &priv->write_wq, wait);
	if (READ_ONCE(priv->gone)) {
		return EPOLLHUP | EPOLLERR;
	}
	if (READ_ONCE(priv->read_buffer_head) !=
	    READ_ONCE(priv->read_buffer_tail)) {
		mask |= EPOLLIN | EPOLLRDNORM;
	}
	if (!READ_ONCE(priv->running_command)) {
		mask |= EPOLLOUT | EPOLLWRNORM;
	}

	return mask;
}

static long st25r391x_unlocked_ioctl(struct file *file, unsigned int cmd,
				     unsigned long arg)
{
	// struct st25r391x_i2c_data *priv = (struct st25r391x_i2c_data *) file->private_data;
	// Fixed size commands.
	switch (cmd) {
	case NFC_RD_GET_PROTOCOL_VERSION: {
		uint64_t version = NFC_PROTOCOL_VERSION_1;
		return copy_to_user((uint64_t *)arg, &version,
				    sizeof(version)) ?
				     -EFAULT :
				     0;
	}
	}

	return -ENOIOCTLCMD;
}

static struct file_operations st25r391x_fops = {
	.owner = THIS_MODULE,
	.open = st25r391x_open,
	.read = st25r391x_read,
	.write = st25r391x_write,
	.release = st25r391x_release,
	.poll = st25r391x_poll,
	.unlocked_ioctl = st25r391x_unlocked_ioctl,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 5, 0)
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

// ========================================================================== //
// Probing, initialization and cleanup
// ========================================================================== //

// Called once the last reference to dev is given back (see
// st25r391x_i2c_data).
static void st25r391x_dev_release(struct device *dev)
{
	kfree(container_of(dev, struct st25r391x_i2c_data, dev));
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
static int st25r391x_i2c_probe(struct i2c_client *i2c,
			       const struct i2c_device_id *id)
#else
static int st25r391x_i2c_probe(struct i2c_client *i2c)
#endif
{
	struct device *dev = &i2c->dev;
	struct st25r391x_i2c_data *priv;
	struct class *class;
	dev_t chrdev;
	int err;
	s32 result;
	u8 buffer[2];

	// Set default
	result = st25r391x_direct_command(i2c,
					  ST25R391X_SET_DEFAULT_COMMAND_CODE);
	if (result < 0) {
		dev_err(dev,
			"st25r391x_i2c_probe: Failed to send set default command %d",
			result);
		return result;
	}

	// Prevent the internal overheat protection to trigger below the junction
	// temperature
	buffer[0] = ST25R391X_TEST_SPACE_OVERHEAT_PROTECTION_REGISTER;
	buffer[1] = ST25R391X_TEST_SPACE_OVERHEAT_PROTECTION_VALUE;
	result = i2c_smbus_write_i2c_block_data(
		i2c, ST25R391X_TEST_ACCESS_COMMAND_CODE, 2, buffer);
	if (result < 0) {
		dev_err(dev,
			"st25r391x_i2c_probe: Failed to write test register %d",
			result);
		return result;
	}

	// Configure IO Configuration Registers
	result = st25r391x_write_registers_check(
		i2c, ST25R391X_IO_CONFIGURATION_1_REGISTER, 2, 0, 0b00100000);
	if (result < 0) {
		dev_err(dev,
			"st25r391x_i2c_probe: Failed to write IO Configuration Registers %d",
			result);
		return result;
	}

	// Read IC identity register to make sure we have a ST25R
	result = st25r391x_read_register_byte(i2c,
					      ST25R391X_IC_IDENTITY_REGISTER);
	if (result < 0) {
		return result;
	}
	if (result != 0b00101010) {
		dev_err(dev,
			"st25r391x_i2c_probe: Unexpected identity register value %d",
			result);
		return -ENODEV;
	}

	// Adjust regulators
	result = st25r391x_write_register_byte_check(
		i2c, ST25R391X_REGULATOR_VOLTAGE_CONTROL_REGISTER, 0b11110000);
	if (result < 0) {
		dev_err(dev,
			"st25r391x_i2c_probe: Failed to write regulator voltage control register: %d",
			result);
		return result;
	}
	result = st25r391x_write_register_byte_check(
		i2c, ST25R391X_REGULATOR_VOLTAGE_CONTROL_REGISTER, 0b01110000);
	if (result < 0) {
		dev_err(dev,
			"st25r391x_i2c_probe: Failed to write regulator voltage control register: %d",
			result);
		return result;
	}

	// Not devm: an open file may outlive the binding (see
	// st25r391x_i2c_data).
	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->i2c = i2c;

	// Everything the file operations and remove() use is ready before
	// /dev/nfc0 appears.
	spin_lock_init(&priv->producer_lock);
	mutex_init(&priv->read_lock);
	mutex_init(&priv->command_lock);
	mutex_init(&priv->open_lock);
	init_waitqueue_head(&priv->read_wq);
	init_waitqueue_head(&priv->write_wq);
	INIT_WORK(&priv->polling_work, st25r391x_do_poll);
	timer_setup(&priv->polling_timer, st25r391x_polling_timer_cb, 0);

	// Register device.
	err = alloc_chrdev_region(&chrdev, 0, 2, DEVICE_NAME);
	if (err < 0) {
		dev_err(dev,
			"st25r391x_i2c_probe: Failed to register character device: %d",
			err);
		goto free_priv;
	}
	priv->chrdev = chrdev;

	// Create device class
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	class = class_create(THIS_MODULE, DEVICE_NAME);
#else
	class = class_create(DEVICE_NAME);
#endif
	if (IS_ERR(class)) {
		err = PTR_ERR(class);
		dev_err(dev, "st25r391x_i2c_probe: class_create failed: %d",
			err);
		goto unregister_chrdev;
	}
	priv->st25r391x_class = class;

	// From here, dev owns priv: put_device() frees it.
	device_initialize(&priv->dev);
	priv->dev.class = class;
	priv->dev.parent = dev;
	priv->dev.devt = chrdev;
	priv->dev.release = st25r391x_dev_release;
	err = dev_set_name(&priv->dev, DEVICE_NAME "%d", MINOR(chrdev));
	if (err)
		goto put_dev;

	cdev_init(&priv->cdev, &st25r391x_fops);
	priv->cdev.owner = THIS_MODULE;
	err = cdev_device_add(&priv->cdev, &priv->dev);
	if (err) {
		dev_err(dev, "st25r391x_i2c_probe: Failed to add the device: %d",
			err);
		goto put_dev;
	}
	i2c_set_clientdata(i2c, priv);

	return 0;

put_dev:
	put_device(&priv->dev);
	priv = NULL; // freed by st25r391x_dev_release()
	class_destroy(class);
unregister_chrdev:
	unregister_chrdev_region(chrdev, 2);
free_priv:
	kfree(priv);
	return err;
}

// Unbinding (rmmod, or the overlay or the I2C device removed) while the
// device may be open. Invariants, for a file that stays open:
// - gone is set under open_lock and command_lock: open() and write() check
//   it under these locks, so none of them schedules the work once
//   stop_polling() below has run;
// - the readers and writers sleeping are woken: they return ENODEV, and
//   poll() EPOLLHUP | EPOLLERR;
// - the device node goes before the polling stops; the field is turned
//   off, then i2c is no longer used.
#if LINUX_VERSION_CODE < KERNEL_VERSION(6,1,0)
static int st25r391x_i2c_remove(struct i2c_client *client)
#else
static void st25r391x_i2c_remove(struct i2c_client *client)
#endif
{
	struct st25r391x_i2c_data *priv = i2c_get_clientdata(client);
	struct class *class = priv->st25r391x_class;
	dev_t chrdev = priv->chrdev;

	mutex_lock(&priv->open_lock);
	mutex_lock(&priv->command_lock);
	WRITE_ONCE(priv->gone, true);
	mutex_unlock(&priv->command_lock);
	mutex_unlock(&priv->open_lock);
	wake_up_interruptible(&priv->read_wq);
	wake_up_interruptible(&priv->write_wq);

	cdev_device_del(&priv->cdev, &priv->dev);
	stop_polling(priv);
	mutex_lock(&priv->command_lock);
	if (priv->field_on)
		(void)st25r391x_turn_field_off(priv);
	mutex_unlock(&priv->command_lock);

	put_device(&priv->dev); // priv may be freed from here
	class_destroy(class);
	unregister_chrdev_region(chrdev, 2);

#if LINUX_VERSION_CODE < KERNEL_VERSION(6,1,0)
	return 0;
#endif
}

#ifdef CONFIG_OF
static const struct of_device_id st25r391x_i2c_ids[] = {
	{
		.compatible = "stm,st25r391x",
	},
	{}
};
MODULE_DEVICE_TABLE(of, st25r391x_i2c_ids);
#endif

static struct i2c_driver st25r391x_i2c_driver = {
    .driver = {
        .name = DRV_NAME,
        .of_match_table = of_match_ptr(st25r391x_i2c_ids),
    },
    .probe              = st25r391x_i2c_probe,
    .remove             = st25r391x_i2c_remove,
};

module_i2c_driver(st25r391x_i2c_driver);

MODULE_DESCRIPTION("STMicroelectronics ST25R3916/7 Driver");
MODULE_AUTHOR("Paul Guyot <pguyot@kallisys.net>");
MODULE_LICENSE("GPL");
