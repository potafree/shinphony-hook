package channels

import (
	"context"
	"sync"
	"time"
)

type job struct {
	channel ChannelConfig
	event   Event
}
type receipt struct {
	code string
	at   time.Time
}
type deliveryKey struct{ channel, id string }

// Dispatcher owns a fixed worker pool and a bounded history. Its recent
// deduplication and delivery status survive retries and multi-phone routing
// within one daemon run.
type Dispatcher struct {
	ctx      context.Context
	cancel   context.CancelFunc
	mu       sync.Mutex
	jobs     chan job
	receipts map[deliveryKey]receipt
	closed   bool
	wg       sync.WaitGroup
	send     func(context.Context, ChannelConfig, Event) string
	outcome  func(ChannelConfig, Event, string)
}

func NewDispatcher(ctx context.Context, send func(context.Context, ChannelConfig, Event) string, outcome func(ChannelConfig, Event, string)) *Dispatcher {
	ctx, cancel := context.WithCancel(ctx)
	d := &Dispatcher{ctx: ctx, cancel: cancel, jobs: make(chan job, 128), receipts: make(map[deliveryKey]receipt), send: send, outcome: outcome}
	for range 4 {
		d.wg.Add(1)
		go d.worker()
	}
	return d
}

func (d *Dispatcher) Submit(c ChannelConfig, e Event) bool {
	key := deliveryKey{c.Name, e.ID}
	d.mu.Lock()
	if old, ok := d.receipts[key]; ok {
		d.mu.Unlock()
		return old.code != "channel_queue_full" && old.code != "channel_shutdown"
	}
	if len(d.receipts) >= 2048 {
		var oldest deliveryKey
		var at time.Time
		for k, r := range d.receipts {
			if r.code != "" && (at.IsZero() || r.at.Before(at)) {
				oldest, at = k, r.at
			}
		}
		if !at.IsZero() {
			delete(d.receipts, oldest)
		}
	}
	code := ""
	if d.closed || d.ctx.Err() != nil {
		code = "channel_shutdown"
	} else {
		select {
		case d.jobs <- job{c, e}:
		default:
			code = "channel_queue_full"
		}
	}
	d.receipts[key] = receipt{code, time.Now()}
	d.mu.Unlock()
	if code != "" && d.outcome != nil {
		d.outcome(c, e, code)
	}
	return code == ""
}

func (d *Dispatcher) worker() {
	defer d.wg.Done()
	for {
		select {
		case <-d.ctx.Done():
			return
		case j := <-d.jobs:
			if d.ctx.Err() != nil {
				d.finish(j, "channel_shutdown")
				return
			}
			ctx, cancel := context.WithTimeout(d.ctx, 5*time.Second)
			code := d.send(ctx, j.channel, j.event)
			cancel()
			d.finish(j, code)
		}
	}
}

func (d *Dispatcher) finish(j job, code string) {
	d.mu.Lock()
	d.receipts[deliveryKey{j.channel.Name, j.event.ID}] = receipt{code, time.Now()}
	d.mu.Unlock()
	if d.outcome != nil {
		d.outcome(j.channel, j.event, code)
	}
}

func (d *Dispatcher) State(id string) (state, code string) {
	d.mu.Lock()
	defer d.mu.Unlock()
	for k, r := range d.receipts {
		if k.id != id {
			continue
		}
		if r.code == "channel_sent" {
			return "sent", r.code
		}
		if r.code == "" {
			state, code = "pending", ""
		} else if state != "pending" {
			state, code = "failed", r.code
		}
	}
	return
}

func (d *Dispatcher) Close() {
	d.mu.Lock()
	d.closed = true
	d.cancel()
	d.mu.Unlock()
	stopped := make(chan struct{})
	go func() { d.wg.Wait(); close(stopped) }()
	select {
	case <-stopped:
		for {
			select {
			case j := <-d.jobs:
				d.finish(j, "channel_shutdown")
			default:
				return
			}
		}
	case <-time.After(2 * time.Second):
	}
}
