// SPDX-License-Identifier: GPL-2.0-or-later
// Deterministic model of the T113 USB IN endpoint. Exercise the exact
// tasklet and completion handlers included in the pinned kernel module.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define UVC_NUM_REQUESTS 4
#define GFP_ATOMIC 1

struct list_head { struct list_head *next, *prev; };
static void init_list(struct list_head *h) { h->prev = h->next = h; }
static bool list_empty(const struct list_head *h) { return h->next == h; }
#define entry(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define list_first_entry(h, type, member) entry((h)->next, type, member)
static void list_add_tail(struct list_head *item, struct list_head *head)
{
    assert(list_empty(item) && item->prev == item);
    item->prev = head->prev;
    item->next = head;
    head->prev->next = item;
    head->prev = item;
}
static void list_del_init(struct list_head *item)
{
    assert(!list_empty(item) && item->prev->next == item && item->next->prev == item);
    item->next->prev = item->prev;
    item->prev->next = item->next;
    init_list(item);
}

// Only ep_lock may be held when sunxi_udc invokes complete() inline.
struct lock { bool held, gate; };
static bool locked;
#define spin_lock_irqsave(lock, flags) do { \
    assert(!locked && !(lock)->held); \
    (flags) = 1; (lock)->held = true; locked = !(lock)->gate; \
} while (0)
#define spin_unlock_irqrestore(lock, flags) do { \
    assert(locked != (lock)->gate && (lock)->held && (flags) == 1); \
    (lock)->held = locked = false; \
} while (0)

struct usb_request {
    struct list_head list;
    void *context;
    int status;
    unsigned serial;
    bool owned, deferred;
};
struct usb_ep {
    unsigned attempted, accepted, completed, inflight, dequeues;
    unsigned fail_at, status_at;
    bool enabled, synchronous, in_call, in_callback, delay_dequeue, completion_started;
};
struct uvc_buffer { unsigned next, left; };
struct uvc_video_queue {
    struct lock irqlock;
    struct uvc_buffer head;
    bool disconnected;
    unsigned discarded;
};
struct tasklet_struct { bool scheduled, running; unsigned passes; };
struct wait_queue { unsigned sleeps, wakes; };
struct uvc_video {
    struct usb_ep *ep;
    struct usb_request *req[UVC_NUM_REQUESTS];
    struct list_head req_free;
    struct lock req_lock, ep_lock;
    struct tasklet_struct pump;
    struct wait_queue drained;
    unsigned pending;
    bool sending, armed;
    struct uvc_video_queue queue;
    void (*encode)(struct usb_request *, struct uvc_video *, struct uvc_buffer *);
};

static void tasklet_schedule(struct tasklet_struct *tasklet)
{
    struct uvc_video *v = entry(tasklet, struct uvc_video, pump);
    assert(v->sending && v->req_lock.held);
    tasklet->scheduled = true; // repeated kicks coalesce
}
static void wake_up(struct wait_queue *w)
{
    struct uvc_video *v = entry(w, struct uvc_video, drained);
    assert(v->req_lock.held && !v->sending && !v->pending);
    ++w->wakes;
}
static struct uvc_buffer *uvcg_queue_head(struct uvc_video_queue *q)
{
    assert(q->irqlock.held);
    return q->head.left ? &q->head : NULL;
}
static void uvcg_queue_cancel(struct uvc_video_queue *q, int disconnect)
{
    unsigned long flags;
    spin_lock_irqsave(&q->irqlock, flags);
    q->disconnected |= disconnect;
    q->discarded += q->head.left;
    q->head.left = 0;
    spin_unlock_irqrestore(&q->irqlock, flags);
}
static void encode(struct usb_request *req, struct uvc_video *v, struct uvc_buffer *buf)
{
    assert(v->queue.irqlock.held && !v->req_lock.held && !req->owned);
    assert(!v->queue.disconnected && buf->left && v->pump.running);
    req->serial = ++buf->next;
    --buf->left;
}

static void usb_ep_disable(struct usb_ep *ep)
{
    assert(!locked && !ep->in_call);
    ep->enabled = false;
}
static int usb_ep_queue(struct usb_ep *, struct usb_request *, int);
static int usb_ep_dequeue(struct usb_ep *, struct usb_request *);
static void tasklet_kill(struct tasklet_struct *);
static void progress(struct wait_queue *);
#define wait_event(w, condition) do { \
    unsigned limit = UVC_NUM_REQUESTS; \
    while (!(condition)) { \
        assert(limit && !locked); --limit; \
        progress(&(w)); \
    } \
} while (0)

#include "../tools/tina/uvc_pump.h"

static void complete(struct usb_request *req, int status)
{
    struct uvc_video *v = req->context;
    struct usb_ep *ep = v->ep;
    assert(!locked && !ep->in_callback && req->owned && ep->inflight);
    ep->in_callback = true;
    --ep->inflight;
    ++ep->completed;
    req->owned = req->deferred = false;
    req->status = status;
    uvc_video_complete(ep, req);
    assert(!locked && !req->owned);
    ep->in_callback = false;
}

static int usb_ep_queue(struct usb_ep *ep, struct usb_request *req, int flags)
{
    struct uvc_video *v = req->context;
    assert(!locked && !ep->in_call && !ep->in_callback);
    assert(v->ep_lock.held && ep->enabled && v->armed);
    assert(v->pump.running && v->sending && flags == GFP_ATOMIC);
    assert(list_empty(&req->list) && !req->owned && v->pending == ep->inflight+1);
    // Check wire order independently of request reuse and completion order.
    assert(req->serial == ++ep->attempted);
    if (ep->fail_at == ep->attempted)
        return -EIO; // queue failure has no corresponding callback
    ep->in_call = true;
    ++ep->accepted;
    ++ep->inflight;
    req->owned = true;
    if (ep->synchronous)
        complete(req, ep->status_at == ep->attempted ? -EOVERFLOW : 0);
    ep->in_call = false;
    return 0;
}

static int usb_ep_dequeue(struct usb_ep *ep, struct usb_request *req)
{
    struct uvc_video *v = req->context;
    assert(!locked && !v->sending && !v->pump.running && !v->pump.scheduled);
    if (!req->owned)
        return -EINVAL;
    ++ep->dequeues;
    if (ep->completion_started) {
        // The controller unlinked the request just before dequeue. Its
        // callback still owns the final hand-off, even on -EINVAL.
        req->deferred = true;
        return -EINVAL;
    }
    if (ep->delay_dequeue)
        req->deferred = true;
    else
        complete(req, -ECONNRESET);
    return 0;
}

static void progress(struct wait_queue *w)
{
    struct uvc_video *v = entry(w, struct uvc_video, drained);
    assert(!v->sending && !v->pump.running);
    ++w->sleeps;
    for (unsigned i = 0; i < UVC_NUM_REQUESTS; ++i)
        if (v->req[i]->deferred) {
            complete(v->req[i], v->ep->completion_started ? 0 : -ECONNRESET);
            return;
        }
    assert(false); // would have hung forever waiting for an unowned request
}

static void balanced(struct uvc_video *v)
{
    unsigned free_count = 0;
    struct list_head *head = &v->req_free;
    for (struct list_head *p = head->next; p != head; p = p->next) {
        struct usb_request *req = entry(p, struct usb_request, list);
        assert(++free_count <= UVC_NUM_REQUESTS && p->next->prev == p);
        assert(req->context == v && !req->owned && !req->deferred);
    }
    assert(!locked && v->pending == v->ep->inflight);
    assert(free_count + v->pending == UVC_NUM_REQUESTS);
    assert(v->ep->accepted == v->ep->completed + v->pending);
}

static void pass(struct uvc_video *v)
{
    const unsigned before = v->ep->attempted;
    assert(!locked && v->pump.scheduled && !v->pump.running);
    v->pump.scheduled = false;
    v->pump.running = true;
    ++v->pump.passes;
    lt_pump((unsigned long)v);
    v->pump.running = false;
    assert(v->ep->attempted - before <= UVC_NUM_REQUESTS);
    balanced(v);
}

static void tasklet_kill(struct tasklet_struct *tasklet)
{
    struct uvc_video *v = entry(tasklet, struct uvc_video, pump);
    assert(!locked && !v->sending && !tasklet->running);
    // tasklet_kill waits for any already scheduled invocation to retire.
    if (tasklet->scheduled)
        pass(v);
    assert(!tasklet->scheduled);
}

struct fixture {
    struct uvc_video video;
    struct usb_request requests[UVC_NUM_REQUESTS];
    struct usb_ep ep;
};

static void start(struct fixture *f, bool synchronous)
{
    struct uvc_video *v = &f->video;
    assert(!v->sending && !v->pending && !v->pump.scheduled);
    // Model STREAMON's fresh request allocation and queue_enable reset.
    memset(&f->ep, 0, sizeof(f->ep));
    memset(&v->queue, 0, sizeof(v->queue));
    memset(f->requests, 0, sizeof(f->requests));
    f->ep.synchronous = synchronous;
    f->ep.enabled = v->ep_lock.gate = true;
    v->ep = &f->ep;
    v->encode = encode;
    init_list(&v->req_free);
    for (unsigned i = 0; i < UVC_NUM_REQUESTS; ++i) {
        struct usb_request *req = &f->requests[i];
        init_list(&req->list);
        v->req[i] = req;
        req->context = v;
        list_add_tail(&req->list, &v->req_free);
    }
    lt_start(v);
    assert(v->sending && !uvcg_video_pump(v));
    balanced(v);
}

static void submit(struct uvc_video *v, unsigned packets)
{
    assert(v->sending && !v->queue.disconnected);
    v->queue.head.left += packets;
    assert(!uvcg_video_pump(v) && v->pump.scheduled);
}

static void stop(struct uvc_video *v)
{
    const unsigned before = v->ep->attempted;
    const unsigned wakes = v->drained.wakes;
    const unsigned pending = v->pending;
    lt_stop(v);
    balanced(v);
    assert(lt_drained(v) && !v->sending && !v->pump.scheduled);
    assert(v->drained.wakes == wakes + !!pending);
    assert(v->ep->attempted == before && !v->queue.head.left);
    assert(!uvcg_video_pump(v) && !v->pump.scheduled);
}

static void synchronous(void)
{
    struct fixture f = {0};
    struct uvc_video *v = &f.video;
    start(&f, true);
    pass(v); // the app completes SET_INTERFACE before the first camera frame
    assert(!v->pump.scheduled && !f.ep.attempted);
    submit(v, 1000);
    submit(v, 1);
    for (unsigned i = 0; i < 251; ++i)
        pass(v);
    assert(f.ep.completed == 1001 && !v->pending && !v->queue.head.left);
    pass(v); // final coalesced completion kick sees an empty video queue
    assert(!v->pump.scheduled);
    submit(v, 7);
    pass(v);
    stop(v);
    assert(f.ep.completed == 1005 && v->queue.discarded == 3);
    puts("PASS inline IN completions, bounded tasklets, FIFO order and stop before a scheduled kick");
}

static void asynchronous(void)
{
    struct fixture f = {0};
    struct uvc_video *v = &f.video;
    start(&f, false);
    submit(v, 11);
    pass(v);
    assert(v->pending == 4 && !v->pump.scheduled);
    submit(v, 1);
    pass(v); // all four requests still belong to the endpoint
    assert(f.ep.accepted == 4 && v->queue.head.left == 8);
    complete(v->req[3], 0);
    complete(v->req[1], 0);
    pass(v);
    assert(v->req[3]->serial == 5 && v->req[1]->serial == 6);
    assert(f.ep.accepted == 6 && v->pending == 4);
    complete(v->req[0], 0);
    stop(v);
    assert(f.ep.dequeues == 3 && !v->drained.sleeps && v->queue.discarded == 6);

    start(&f, false);
    f.ep.delay_dequeue = true;
    submit(v, 7);
    pass(v);
    stop(v);
    assert(v->drained.sleeps == 4 && f.ep.completed == 4 && v->drained.wakes == 2);
    // Same object can stream again after cancellation and delayed callbacks.
    start(&f, false);
    submit(v, 3);
    pass(v);
    complete(v->req[2], 0);
    complete(v->req[1], 0);
    complete(v->req[0], 0);
    pass(v);
    assert(!v->pump.scheduled && f.ep.completed == 3);
    stop(v);
    puts("PASS async saturation, reordered completions, immediate and deferred cancel, restart");
}

static void errors(void)
{
    struct fixture f = {0};
    struct uvc_video *v = &f.video;
    start(&f, false);
    f.ep.fail_at = 3;
    submit(v, 9);
    pass(v);
    assert(v->queue.disconnected && v->queue.discarded == 6);
    assert(v->pending == 2 && f.ep.accepted == 2);
    stop(v);

    start(&f, true);
    f.ep.status_at = 2;
    submit(v, 9);
    pass(v);
    assert(v->queue.disconnected && f.ep.completed == 2 && !v->pending);
    stop(v);

    start(&f, false);
    submit(v, 9);
    pass(v);
    complete(v->req[2], -ESHUTDOWN);
    assert(v->queue.disconnected && v->queue.discarded == 5);
    complete(v->req[1], 0); // successful late retirement cannot revive a canceled buffer
    pass(v);
    assert(f.ep.attempted == 4 && v->pending == 2);
    stop(v);

    start(&f, true);
    submit(v, 1);
    pass(v);
    stop(v);
    assert(f.ep.completed == 1 && !v->queue.disconnected);
    puts("PASS failed submission, inline transfer error, unplug and clean recovery");
}

static void racing_stop(void)
{
    struct fixture f = {0};
    struct uvc_video *v = &f.video;
    // release() also calls stop on nodes which have never streamed.
    lt_stop(v);
    assert(!v->drained.sleeps && !v->drained.wakes);
    start(&f, false);
    submit(v, 18);
    pass(v);
    complete(v->req[0], 0);
    f.ep.synchronous = true;
    pass(v);
    assert(v->pending == 3 && f.ep.accepted == 8 && v->pump.scheduled);
    f.ep.completion_started = true;
    stop(v);
    assert(v->drained.sleeps == 3 && v->drained.wakes == 1);
    assert(f.ep.completed == 8 && v->queue.discarded == 10);
    // STREAMOFF freed the requests before release() stops a second time.
    memset(v->req, 0, sizeof(v->req));
    init_list(&v->req_free);
    lt_stop(v);
    assert(!v->pump.scheduled && !v->pending && v->drained.wakes == 1);
    puts("PASS mixed completions, dequeue racing retirement and repeated stop");
}

static void alt_zero(void)
{
    struct fixture f = {0};
    struct uvc_video *v = &f.video;
    start(&f, true);
    submit(v, 18);
    pass(v);
    assert(v->pump.scheduled && f.ep.accepted == 4);
    lt_disable_ep(v); // host disabled the endpoint before userspace saw STREAMOFF
    assert(!v->armed && !v->ep_lock.held && !f.ep.enabled);
    f.ep.enabled = true; // even a rapid alt 1 cannot revive an old stream
    pass(v);
    assert(f.ep.attempted == 4 && v->queue.disconnected);
    stop(v);
    start(&f, false);
    submit(v, 2);
    pass(v);
    lt_disable_ep(v);
    complete(v->req[0], -ESHUTDOWN);
    complete(v->req[1], -ESHUTDOWN);
    stop(v);
    assert(f.ep.completed == 2);
    puts("PASS SET_INTERFACE(0) races scheduled work, rapid alt 1 and pending completions");
}

int main(void)
{
    synchronous();
    asynchronous();
    errors();
    racing_stop();
    alt_zero();
    return 0;
}
