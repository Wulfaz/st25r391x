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

#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/circ_buf.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "st25r391x.h"
#include "st25r391x_dev.h"

// Copies count bytes to the read buffer at head, wrapping at its end, and
// returns the head that follows them.
static unsigned long st25r391x_copy_to_buffer(struct st25r391x_i2c_data *priv,
					      unsigned long head,
					      const void *data, size_t count)
{
	size_t first = min_t(size_t, count, CIRCULAR_BUFFER_SIZE - head);

	memcpy(&priv->read_buffer[head], data, first);
	memcpy(priv->read_buffer, (const u8 *)data + first, count - first);
	return (head + count) & (CIRCULAR_BUFFER_SIZE - 1);
}

// Queues a message (header, then payload) for read(). The head is published
// once the whole message is in the buffer: a reader never sees part of a
// message. A message that does not fit is dropped whole.
void st25r391x_write_to_device(struct st25r391x_i2c_data *priv,
			       u8 message_type, const void *payload,
			       u16 payload_len)
{
	struct nfc_message_header header = {
		.message_type = message_type,
		.payload_length = payload_len,
	};
	unsigned long head;
	unsigned long tail;

	spin_lock(&priv->producer_lock);
	head = priv->read_buffer_head;
	/* Read tail before writing contents at head. */
	tail = smp_load_acquire(&priv->read_buffer_tail);
	if (CIRC_SPACE(head, tail, CIRCULAR_BUFFER_SIZE) <
	    sizeof(header) + payload_len) {
		dev_err_ratelimited(&priv->i2c->dev,
			"Not writing to device as circular buffer would overflow");
	} else {
		head = st25r391x_copy_to_buffer(priv, head, &header,
						sizeof(header));
		head = st25r391x_copy_to_buffer(priv, head, payload,
						payload_len);
		/* Finish writing contents before publishing the new head. */
		smp_store_release(&priv->read_buffer_head, head);
		wake_up_interruptible(&priv->read_wq);
	}
	spin_unlock(&priv->producer_lock);
}
