// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * T113 / Tina 5.4.61. The stock sunxi_udc may finish an IN request inside
 * usb_ep_queue(). Serialize the isochronous writer without holding either
 * callback lock across the call. A completion only retires work and kicks the
 * tasklet. Streamoff prevents new submissions before freeing any requests.
 * Included by the private, pinned uvc_video.c build and the host test.
 */
static void lt_return_request(struct uvc_video *video, struct usb_request *req,
			      bool kick)
{
	unsigned long flags;

	spin_lock_irqsave(&video->req_lock, flags);
	list_add_tail(&req->list, &video->req_free);
	--video->pending;
	if (kick && video->sending)
		tasklet_schedule(&video->pump);
	if (!video->pending && !video->sending)
		wake_up(&video->drained);
	spin_unlock_irqrestore(&video->req_lock, flags);
}

static void uvc_video_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct uvc_video *video = req->context;

	if (req->status)
		uvcg_queue_cancel(&video->queue, 1);
	lt_return_request(video, req, req->status == 0);
}

/* SET_INTERFACE(0) and disconnect run before userspace sees STREAMOFF.
 * Serialize the final queue call with endpoint shutdown. The completion
 * path never takes ep_lock, even when invoked inline by the controller.
 * A subsequent alt 1 must wait for a fresh userspace STREAMON. */
void lt_disable_ep(struct uvc_video *video)
{
	unsigned long flags;

	spin_lock_irqsave(&video->ep_lock, flags);
	video->armed = false;
	usb_ep_disable(video->ep);
	spin_unlock_irqrestore(&video->ep_lock, flags);
}

static int lt_submit(struct uvc_video *video, struct usb_request *req)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&video->ep_lock, flags);
	ret = video->armed ? usb_ep_queue(video->ep, req, GFP_ATOMIC) : -ESHUTDOWN;
	spin_unlock_irqrestore(&video->ep_lock, flags);
	return ret;
}

static void lt_pump(unsigned long data)
{
	struct uvc_video *video = (struct uvc_video *)data;
	struct uvc_video_queue *queue = &video->queue;
	unsigned long flags;
	unsigned int i;

	/* Bound one softirq pass even if every transfer completes inline. */
	for (i = 0; i < UVC_NUM_REQUESTS; ++i) {
		struct usb_request *req;
		struct uvc_buffer *buf;

		spin_lock_irqsave(&video->req_lock, flags);
		if (!video->sending || list_empty(&video->req_free)) {
			spin_unlock_irqrestore(&video->req_lock, flags);
			return;
		}
		req = list_first_entry(&video->req_free, struct usb_request, list);
		list_del_init(&req->list);
		++video->pending;
		spin_unlock_irqrestore(&video->req_lock, flags);

		spin_lock_irqsave(&queue->irqlock, flags);
		buf = uvcg_queue_head(queue);
		if (buf)
			video->encode(req, video, buf);
		spin_unlock_irqrestore(&queue->irqlock, flags);
		if (!buf) {
			lt_return_request(video, req, false);
			return;
		}

		if (lt_submit(video, req) < 0) {
			uvcg_queue_cancel(queue, 1);
			lt_return_request(video, req, false);
			return;
		}
	}
}

int uvcg_video_pump(struct uvc_video *video)
{
	unsigned long flags;

	spin_lock_irqsave(&video->req_lock, flags);
	if (video->sending)
		tasklet_schedule(&video->pump);
	spin_unlock_irqrestore(&video->req_lock, flags);
	return 0;
}

static bool lt_drained(struct uvc_video *video)
{
	unsigned long flags;
	bool done;

	spin_lock_irqsave(&video->req_lock, flags);
	done = !video->pending;
	spin_unlock_irqrestore(&video->req_lock, flags);
	return done;
}

static void lt_start(struct uvc_video *video)
{
	unsigned long flags;

	spin_lock_irqsave(&video->ep_lock, flags);
	video->armed = video->ep->enabled;
	spin_unlock_irqrestore(&video->ep_lock, flags);
	spin_lock_irqsave(&video->req_lock, flags);
	video->sending = true;
	spin_unlock_irqrestore(&video->req_lock, flags);
}

static void lt_stop(struct uvc_video *video)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&video->req_lock, flags);
	video->sending = false;
	spin_unlock_irqrestore(&video->req_lock, flags);
	tasklet_kill(&video->pump);

	for (i = 0; i < UVC_NUM_REQUESTS; ++i)
		if (video->req[i] && !lt_drained(video))
			usb_ep_dequeue(video->ep, video->req[i]);
	wait_event(video->drained, lt_drained(video));
	uvcg_queue_cancel(&video->queue, 0);
}
