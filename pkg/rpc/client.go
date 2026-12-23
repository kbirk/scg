package rpc

import (
	"context"
	"errors"
	"fmt"
	"io"
	"sync"
	"sync/atomic"
	"time"

	"github.com/kbirk/scg/pkg/log"
	"github.com/kbirk/scg/pkg/serialize"
)

type Client struct {
	conf      ClientConfig
	transport ClientTransport

	// mu guards the connection state below. It is never held across network
	// I/O (dial, send): a slow peer must not stall unrelated calls, Close, or
	// the receive goroutine's response dispatch.
	mu            sync.Mutex
	conn          Connection
	connGen       uint64    // bumped on every (re)connect and on Close; guards stale teardown
	dialing       *dialCall // in-flight dial shared by concurrent callers
	requests      map[uint64]chan callResult
	streams       map[uint64]*ClientStream
	requestID     uint64
	schemaChecked map[methodKey]bool // methods whose fingerprint the server on conn has accepted
	keepaliveStop chan struct{}

	lastActivity atomic.Int64 // UnixNano of the last frame received (keepalive)

	middlewareMu sync.Mutex                   // serializes writers of middleware
	middleware   atomic.Pointer[[]Middleware] // copy-on-write; read lock-free per call
}

type methodKey struct {
	serviceID uint64
	methodID  uint64
}

// dialCall is a single in-flight connection attempt that concurrent callers
// wait on instead of dialing in parallel.
type dialCall struct {
	done chan struct{}
	err  error
}

// callResult completes a pending call: the response frame, or the reason the
// connection went away before one arrived.
type callResult struct {
	reader *serialize.Reader
	err    error
}

type ClientConfig struct {
	Transport  ClientTransport
	ErrHandler func(error)
	middleware []Middleware
	Logger     log.Logger
	// StreamRecvBufferSize and StreamRecvBufferBytes bound each stream's inbound
	// queue, in messages (0 = 1024) and in bytes (0 = 64 MiB). A stream whose
	// reader falls that far behind is ended with an error.
	StreamRecvBufferSize  int
	StreamRecvBufferBytes int
	// KeepaliveInterval, if > 0, enables connection-level keepalive: a PING is
	// sent after this much idle time. KeepaliveTimeout is the max idle time before
	// the connection is declared dead (defaults to 2*KeepaliveInterval; a value
	// not greater than KeepaliveInterval is raised to 2*KeepaliveInterval, since
	// otherwise an idle connection would be declared dead before it is probed).
	KeepaliveInterval time.Duration
	KeepaliveTimeout  time.Duration
}

func NewClient(conf ClientConfig) *Client {
	c := &Client{
		conf:      conf,
		transport: conf.Transport,
		requests:  make(map[uint64]chan callResult),
		streams:   make(map[uint64]*ClientStream),
	}
	mw := append([]Middleware(nil), conf.middleware...)
	c.middleware.Store(&mw)
	return c
}

// Middleware appends a client middleware. It is safe to call concurrently with
// in-flight calls; calls that start afterwards see the new middleware.
func (c *Client) Middleware(middleware Middleware) {
	c.middlewareMu.Lock()
	defer c.middlewareMu.Unlock()
	old := *c.middleware.Load()
	next := make([]Middleware, len(old), len(old)+1)
	copy(next, old)
	next = append(next, middleware)
	c.middleware.Store(&next)
}

// GetMiddleware returns the current middleware chain. The returned slice is a
// snapshot and must not be modified.
func (c *Client) GetMiddleware() []Middleware {
	return *c.middleware.Load()
}

// Close closes the current connection and fails in-flight requests and streams.
// It does not wait for an in-progress dial: a dial that completes after Close is
// discarded. The client remains usable; a later call reconnects.
func (c *Client) Close() error {
	c.mu.Lock()
	c.connGen++ // the closed connection's goroutines become stale: no ErrHandler
	// Detach any in-flight dial: it will be discarded when it completes, so
	// calls made after Close must start a fresh dial rather than wait on it.
	c.dialing = nil
	c.stopKeepaliveUnsafe()
	conn := c.conn
	c.conn = nil
	requests := c.requests
	c.requests = make(map[uint64]chan callResult)
	streams := c.streams
	c.streams = make(map[uint64]*ClientStream)
	c.mu.Unlock()

	var err error
	if conn != nil {
		err = conn.Close()
	}
	// Each channel is buffered (1) and was removed from the map under the lock,
	// so this is its only sender: the sends cannot block.
	for _, ch := range requests {
		ch <- callResult{err: ErrConnectionClosed}
	}
	for _, s := range streams {
		s.die(ErrConnectionClosed)
	}
	return err
}

// teardown detaches the connection identified by gen (if it is still current)
// and fails its in-flight requests and streams with cause. It reports whether
// it acted.
func (c *Client) teardown(gen uint64, cause error) bool {
	c.mu.Lock()
	if gen != c.connGen {
		// Stale connection; its teardown already happened (or Close ran).
		c.mu.Unlock()
		return false
	}
	c.connGen++
	c.stopKeepaliveUnsafe()
	conn := c.conn
	c.conn = nil
	requests := c.requests
	c.requests = make(map[uint64]chan callResult)
	streams := c.streams
	c.streams = make(map[uint64]*ClientStream)
	c.mu.Unlock()

	if conn != nil {
		conn.Close()
	}
	for _, s := range streams {
		s.die(cause)
	}
	for _, ch := range requests {
		ch <- callResult{err: cause}
	}
	return true
}

// handleError tears down the connection identified by gen and fails its
// in-flight requests/streams, reporting err to the ErrHandler. A stale gen (a
// connection already replaced or closed) is ignored.
func (c *Client) handleError(gen uint64, err error) error {
	if !c.teardown(gen, fmt.Errorf("connection error: %w", err)) {
		return err
	}
	c.logError("Encountered error: " + err.Error())
	if c.conf.ErrHandler != nil {
		c.conf.ErrHandler(err)
	}
	return err
}

// handleConnectionClosed tears down the connection identified by gen after a
// clean close, failing its in-flight requests and streams so they don't hang.
// Unlike handleError it does not log or invoke ErrHandler — a close is normal.
func (c *Client) handleConnectionClosed(gen uint64) {
	c.teardown(gen, ErrConnectionClosed)
}

func (c *Client) logDebug(msg string) {
	if c.conf.Logger != nil {
		c.conf.Logger.Debug(msg)
	}
}

func (c *Client) logInfo(msg string) {
	if c.conf.Logger != nil {
		c.conf.Logger.Info(msg)
	}
}

func (c *Client) logWarn(msg string) {
	if c.conf.Logger != nil {
		c.conf.Logger.Warn(msg)
	}
}

func (c *Client) logError(msg string) {
	if c.conf.Logger != nil {
		c.conf.Logger.Error(msg)
	}
}

func (c *Client) dial(ctx context.Context) (Connection, error) {
	if ct, ok := c.transport.(ContextClientTransport); ok {
		return ct.ConnectContext(ctx)
	}
	return c.transport.Connect()
}

func isContextErr(err error) bool {
	return errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded)
}

// ensureConnected returns the current connection and its generation, dialing
// if necessary. Concurrent callers share one dial; each waits only as long as
// its own ctx allows. The dial runs without holding c.mu.
func (c *Client) ensureConnected(ctx context.Context) (Connection, uint64, error) {
	for {
		c.mu.Lock()
		if c.conn != nil {
			conn, gen := c.conn, c.connGen
			c.mu.Unlock()
			return conn, gen, nil
		}
		if d := c.dialing; d != nil {
			c.mu.Unlock()
			select {
			case <-d.done:
			case <-ctx.Done():
				return nil, 0, ctx.Err()
			}
			if d.err != nil && !(isContextErr(d.err) && ctx.Err() == nil) {
				return nil, 0, d.err
			}
			// Either connected, or the dialer gave up because of its own
			// context while ours is still live: loop and re-check / re-dial.
			continue
		}
		d := &dialCall{done: make(chan struct{})}
		c.dialing = d
		startGen := c.connGen
		c.mu.Unlock()

		c.logDebug("Connecting to server")
		conn, err := c.dial(ctx)

		c.mu.Lock()
		if c.dialing == d {
			c.dialing = nil
		}
		if err == nil && c.connGen != startGen {
			// Close() ran while we were dialing: discard the new connection.
			err = ErrConnectionClosed
			c.mu.Unlock()
			conn.Close()
		} else if err != nil {
			c.mu.Unlock()
		} else {
			gen := c.attachUnsafe(conn)
			c.mu.Unlock()
			d.err = nil
			close(d.done)
			return conn, gen, nil
		}
		d.err = err
		close(d.done)
		return nil, 0, err
	}
}

// attachUnsafe installs conn as the current connection and starts its receive
// and keepalive goroutines. Caller holds c.mu.
func (c *Client) attachUnsafe(conn Connection) uint64 {
	c.conn = conn
	c.schemaChecked = make(map[methodKey]bool)
	c.connGen++
	gen := c.connGen
	c.lastActivity.Store(time.Now().UnixNano())

	go c.receiveLoop(conn, gen)

	if c.conf.KeepaliveInterval > 0 {
		stop := make(chan struct{})
		c.keepaliveStop = stop
		interval := c.conf.KeepaliveInterval
		timeout := c.conf.KeepaliveTimeout
		if timeout <= interval {
			timeout = 2 * interval
		}
		go c.keepaliveLoop(conn, gen, interval, timeout, stop)
	}
	return gen
}

func (c *Client) receiveLoop(conn Connection, gen uint64) {
	var pongInFlight atomic.Bool
	for {
		bs, err := conn.Receive()
		if err != nil {
			// A clean close is not an error, but the in-flight requests/streams
			// must still be failed so they don't hang.
			if IsConnectionClosed(err) {
				c.logDebug("Connection closed normally")
				c.handleConnectionClosed(gen)
				return
			}
			c.handleError(gen, err)
			return
		}
		c.lastActivity.Store(time.Now().UnixNano())

		reader := serialize.NewReader(bs)

		var prefix [16]byte
		err = DeserializePrefix(&prefix, reader)
		if err != nil {
			c.handleError(gen, err)
			return
		}

		switch prefix {
		case ResponsePrefix:
			var requestID uint64
			err = serialize.DeserializeUInt64(&requestID, reader)
			if err != nil {
				c.handleError(gen, err)
				return
			}

			c.mu.Lock()
			ch, ok := c.requests[requestID]
			delete(c.requests, requestID)
			c.mu.Unlock()

			if !ok {
				// A context cancellation cleaned up the request before the
				// response arrived. Discard the response.
				continue
			}

			ch <- callResult{reader: reader}

		case StreamPrefix:
			if err := c.handleStreamFrame(conn, reader, &pongInFlight); err != nil {
				c.handleError(gen, err)
				return
			}

		default:
			c.handleError(gen, fmt.Errorf("unexpected prefix: %v", prefix))
			return
		}
	}
}

// sendAsync sends a small control frame without blocking the caller, keeping at
// most one such send in flight per flag. A stuck peer therefore cannot block
// the receive or keepalive goroutine (the keepalive can still detect the dead
// connection and close it, which unblocks the stuck write).
func sendAsync(conn Connection, frame []byte, inFlight *atomic.Bool) {
	if !inFlight.CompareAndSwap(false, true) {
		return
	}
	go func() {
		defer inFlight.Store(false)
		_ = conn.Send(frame, 0)
	}()
}

// keepaliveLoop periodically probes the connection with a PING when idle and
// fails the connection if no frame arrives within the timeout window. It exits
// when stop is closed (on disconnect).
func (c *Client) keepaliveLoop(conn Connection, gen uint64, interval, timeout time.Duration, stop chan struct{}) {
	ticker := time.NewTicker(interval)
	defer ticker.Stop()

	var pingInFlight atomic.Bool
	for {
		select {
		case <-stop:
			return
		case <-ticker.C:
			idle := time.Since(time.Unix(0, c.lastActivity.Load()))
			if idle > timeout {
				c.handleError(gen, fmt.Errorf("keepalive timeout: no activity for %s", idle))
				return
			}
			// Probe once idle for half an interval (not a full one): the check
			// only runs once per tick, so waiting a full interval could leave an
			// idle connection unprobed for almost two intervals, and tick jitter
			// would then trip the 2x-interval timeout on a healthy peer.
			if idle >= interval/2 {
				sendAsync(conn, serializeStreamControl(StreamFramePing), &pingInFlight)
			}
		}
	}
}

// stopKeepaliveUnsafe stops the keepalive loop (caller holds mu).
func (c *Client) stopKeepaliveUnsafe() {
	if c.keepaliveStop != nil {
		close(c.keepaliveStop)
		c.keepaliveStop = nil
	}
}

// pendingCall is a request that has been sent.
type pendingCall struct {
	conn      Connection
	connGen   uint64
	requestID uint64
	serviceID uint64
	methodID  uint64
	schema    uint64 // sent with the request (0 = none)
	result    chan callResult
}

func (c *Client) sendMessage(ctx context.Context, serviceID uint64, methodID uint64, schema uint64, msg Message) (*pendingCall, error) {
	if err := ctx.Err(); err != nil {
		return nil, err // too late already: don't have the server start on it
	}
	conn, gen, err := c.ensureConnected(ctx)
	if err != nil {
		return nil, err
	}

	// Register the request before sending so the response cannot be missed.
	// With a buffered channel of size 1, a late send succeeds without blocking.
	ch := make(chan callResult, 1)
	c.mu.Lock()
	if c.connGen != gen {
		// The connection was torn down between connecting and registering.
		c.mu.Unlock()
		return nil, ErrConnectionClosed
	}
	requestID := c.requestID
	c.requestID++
	c.requests[requestID] = ch
	if c.schemaChecked[methodKey{serviceID, methodID}] {
		schema = 0
	}
	c.mu.Unlock()

	wire := newWireContext(ctx, schema)
	size := int(serialize.BitsToBytes(
		BitSizePrefix() +
			wire.bitSize() +
			serialize.BitSizeUInt64(requestID) +
			serialize.BitSizeUInt64(serviceID) +
			serialize.BitSizeUInt64(methodID) +
			msg.BitSize()))

	writer := getWriter(size)
	defer putWriter(writer)

	SerializePrefix(writer, RequestPrefix)
	wire.serialize(writer)
	serialize.SerializeUInt64(writer, requestID)
	serialize.SerializeUInt64(writer, serviceID)
	serialize.SerializeUInt64(writer, methodID)
	msg.Serialize(writer)

	// Send without holding c.mu; the connection serializes its own writes.
	if err := conn.Send(writer.Bytes(), serviceID); err != nil {
		c.mu.Lock()
		delete(c.requests, requestID)
		c.mu.Unlock()
		if IsConnectionClosed(err) {
			c.handleConnectionClosed(gen)
			return nil, err
		}
		if errors.Is(err, ErrMessageTooLarge) {
			// A local size check, not a connection failure.
			return nil, err
		}
		return nil, c.handleError(gen, err)
	}
	return &pendingCall{
		conn:      conn,
		connGen:   gen,
		requestID: requestID,
		serviceID: serviceID,
		methodID:  methodID,
		schema:    schema,
		result:    ch,
	}, nil
}

// markSchemaChecked records that the server has answered a call that carried the
// fingerprint of its method's messages, so that calls on the same connection need
// not carry it any more.
func (c *Client) markSchemaChecked(call *pendingCall) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.connGen == call.connGen {
		c.schemaChecked[methodKey{call.serviceID, call.methodID}] = true
	}
}

func (c *Client) receiveMessage(ctx context.Context, call *pendingCall) (*serialize.Reader, error) {
	select {
	case res := <-call.result:
		if res.err != nil {
			return nil, res.err
		}
		reader := res.reader

		var responseType uint8
		if err := serialize.DeserializeUInt8(&responseType, reader); err != nil {
			return nil, fmt.Errorf("malformed response: %w", err)
		}

		if responseType == MessageResponse {
			if call.schema != 0 {
				c.markSchemaChecked(call)
			}
			return reader, nil
		}

		var errMsg string
		if err := serialize.DeserializeString(&errMsg, reader); err != nil {
			return nil, fmt.Errorf("malformed error response: %w", err)
		}
		// The error code is optional: most errors, and all from an older server,
		// end here, leaving at most the padding of the final byte.
		var code uint8
		if reader.RemainingBits() >= 8 {
			if err := serialize.DeserializeUInt8(&code, reader); err != nil {
				return nil, fmt.Errorf("malformed error response: %w", err)
			}
		}
		return nil, lateError(ctx, newRemoteError(errMsg, code))
	case <-ctx.Done():
		// Context cancelled or timed out — clean up the request entry so the
		// receive goroutine doesn't deliver to the orphaned channel.
		c.mu.Lock()
		_, pending := c.requests[call.requestID]
		delete(c.requests, call.requestID)
		c.mu.Unlock()
		if pending {
			call.abandon(ctx)
		}
		return nil, ctx.Err()
	}
}

// lateError returns the error to report for err, which the server sent. The server
// knows ctx's deadline and usually fails the call when it passes, and that error
// can arrive before this side's timer has fired.
func lateError(ctx context.Context, err error) error {
	if deadline, ok := ctx.Deadline(); ok && !time.Now().Before(deadline) {
		return context.DeadlineExceeded
	}
	return err
}

// abandon tells the server that the caller, whose ctx is done, no longer wants
// the answer. The server was sent ctx's deadline with the request, so it needs no
// telling when that has passed.
func (p *pendingCall) abandon(ctx context.Context) {
	if _, ok := ctx.Deadline(); ok && errors.Is(ctx.Err(), context.DeadlineExceeded) {
		return
	}
	// Not on the caller's goroutine: a write can block behind a peer that has
	// stopped reading, and the caller must return now.
	go func() {
		_ = p.conn.Send(serializeStreamClose(p.requestID, RequestCancelled, "request cancelled by client"), p.serviceID)
	}()
}

// Call sends a request and waits for its response, or for ctx to be done. The
// server is told of ctx's deadline and of its cancellation, so the handler's
// context ends with ctx.
func (c *Client) Call(ctx context.Context, serviceID uint64, methodID uint64, msg Message) (*serialize.Reader, error) {
	return c.CallWithSchema(ctx, serviceID, methodID, 0, msg)
}

// CallWithSchema is Call for a method whose messages have the fingerprint schema.
// It fails with ErrSchemaMismatch if the server was generated from different
// definitions of them. Generated clients use it.
func (c *Client) CallWithSchema(ctx context.Context, serviceID uint64, methodID uint64, schema uint64, msg Message) (*serialize.Reader, error) {
	call, err := c.sendMessage(ctx, serviceID, methodID, schema, msg)
	if err != nil {
		return nil, err
	}

	return c.receiveMessage(ctx, call)
}

// OpenStream opens a bidirectional stream against the given service/method. The
// returned ClientStream is registered with the client demux before the OPEN
// frame is sent, so no inbound frame can be missed.
//
// ctx governs the whole stream, not just opening it: once it is done, the stream
// ends on both sides.
func (c *Client) OpenStream(ctx context.Context, serviceID uint64, methodID uint64) (*ClientStream, error) {
	return c.OpenStreamWithSchema(ctx, serviceID, methodID, 0)
}

// OpenStreamWithSchema is OpenStream for a method whose messages have the
// fingerprint schema. The stream ends with ErrSchemaMismatch if the server was
// generated from different definitions of them. Generated clients use it.
func (c *Client) OpenStreamWithSchema(ctx context.Context, serviceID uint64, methodID uint64, schema uint64) (*ClientStream, error) {
	conn, gen, err := c.ensureConnected(ctx)
	if err != nil {
		return nil, err
	}

	c.mu.Lock()
	if c.connGen != gen {
		c.mu.Unlock()
		return nil, ErrConnectionClosed
	}
	streamID := c.requestID
	c.requestID++
	stream := newClientStream(c, conn, ctx, streamID, serviceID, c.conf.StreamRecvBufferSize, c.conf.StreamRecvBufferBytes)
	c.streams[streamID] = stream
	c.mu.Unlock()

	if err := conn.Send(serializeStreamOpen(ctx, streamID, serviceID, methodID, schema), serviceID); err != nil {
		c.removeStream(streamID)
		stream.die(err)
		if IsConnectionClosed(err) {
			c.handleConnectionClosed(gen)
			return nil, err
		}
		if errors.Is(err, ErrMessageTooLarge) {
			// A local size check, not a connection failure.
			return nil, err
		}
		return nil, c.handleError(gen, err)
	}
	// Only now, so a cancellation cannot reach the server ahead of the OPEN.
	stream.watchContext()
	return stream, nil
}

func (c *Client) removeStream(streamID uint64) {
	c.mu.Lock()
	delete(c.streams, streamID)
	c.mu.Unlock()
}

// handleStreamFrame routes an inbound stream frame to the correct ClientStream.
// Runs on the connection's single receive goroutine, preserving per-stream order.
func (c *Client) handleStreamFrame(conn Connection, reader *serialize.Reader, pongInFlight *atomic.Bool) error {
	var streamID uint64
	if err := serialize.DeserializeUInt64(&streamID, reader); err != nil {
		return err
	}

	var frameKind uint8
	if err := serialize.DeserializeUInt8(&frameKind, reader); err != nil {
		return err
	}

	// Connection-level keepalive frames are not associated with a stream.
	if frameKind == StreamFramePing {
		sendAsync(conn, serializeStreamControl(StreamFramePong), pongInFlight)
		return nil
	}
	if frameKind == StreamFramePong {
		return nil // liveness already recorded via lastActivity
	}

	c.mu.Lock()
	stream, ok := c.streams[streamID]
	c.mu.Unlock()

	if !ok {
		// Unknown stream (already closed/cancelled locally) — discard.
		return nil
	}

	switch frameKind {
	case StreamFrameMessage:
		if stream.deliver(reader) {
			// Bounded buffer overflowed: notify the server and drop the stream.
			_ = conn.Send(serializeStreamClose(streamID, StreamStatusError, errStreamOverflow.Error()), stream.serviceID)
			c.removeStream(streamID)
		}

	case StreamFrameHalfClose:
		// Server is done sending; surface a clean EOF on Recv. The client may
		// still Send until it CloseSends or the stream is fully closed.
		stream.closeRecv(io.EOF)

	case StreamFrameClose:
		var status uint8
		if err := serialize.DeserializeUInt8(&status, reader); err != nil {
			return err
		}
		var message string
		if err := serialize.DeserializeString(&message, reader); err != nil {
			return err
		}
		if status == StreamStatusOK {
			stream.die(io.EOF)
		} else {
			if message == "" {
				message = "stream closed with error"
			}
			stream.die(lateError(stream.ctx, newRemoteError(message, status)))
		}
		c.removeStream(streamID)

	default:
		return fmt.Errorf("unknown stream frame kind: %d", frameKind)
	}

	return nil
}
