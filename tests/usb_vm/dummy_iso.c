// SPDX-License-Identifier: GPL-2.0
			if (usb_urb_dir_in(urb) && !urb->num_sgs) {
				/* Test-only ISO transport. Preserve USB request boundaries,
				 * without claiming hardware scheduling or bus timing. */
				void *base = urb->transfer_buffer;
				u32 size = urb->transfer_buffer_length, used = 0;
				int i;
				for (i = 0; i < urb->number_of_packets; ++i) {
					struct usb_iso_packet_descriptor *p = &urb->iso_frame_desc[i];
					int rc = -EINPROGRESS;
					if (p->offset > size || p->length > size - p->offset) {
						p->status = -EINVAL;
						p->actual_length = 0;
						continue;
					}
					urb->transfer_buffer = base + p->offset;
					urb->transfer_buffer_length = p->length;
					urb->actual_length = 0;
					transfer(dum_hcd, urb, ep, p->length, &rc);
					p->status = rc == -EINPROGRESS ? 0 : rc;
					p->actual_length = urb->actual_length;
					used += p->actual_length;
				}
				urb->transfer_buffer = base;
				urb->transfer_buffer_length = size;
				urb->actual_length = used;
				status = 0;
			} else {
				status = -EINVAL;
			}
