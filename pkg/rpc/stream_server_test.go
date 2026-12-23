package rpc

import (
	"context"
	"errors"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/kbirk/scg/pkg/serialize"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

// recordingConn is a fake Connection that records the frames written to it, for
// asserting the server's control responses without a real transport.
type recordingConn struct {
	mu     sync.Mutex
	sent   [][]byte
	closed bool
}

func (c *recordingConn) Send(data []byte, serviceID uint64) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	b := make([]byte, len(data))
	copy(b, data)
	c.sent = append(c.sent, b)
	return nil
}

func (c *recordingConn) Receive() ([]byte, error) { return nil, errors.New("connection closed") }

func (c *recordingConn) Close() error {
	c.mu.Lock()
	c.closed = true
	c.mu.Unlock()
	return nil
}

// closeMessages deserializes every recorded CLOSE frame and returns their status
// messages. Frames are bit-packed, so the payload must be parsed rather than
// byte-searched.
func (c *recordingConn) closeMessages() []string {
	c.mu.Lock()
	defer c.mu.Unlock()
	var msgs []string
	for _, f := range c.sent {
		r := serialize.NewReader(f)
		var prefix [16]byte
		if DeserializePrefix(&prefix, r) != nil || prefix != StreamPrefix {
			continue
		}
		var streamID uint64
		if serialize.DeserializeUInt64(&streamID, r) != nil {
			continue
		}
		var kind uint8
		if serialize.DeserializeUInt8(&kind, r) != nil || kind != StreamFrameClose {
			continue
		}
		var status uint8
		if serialize.DeserializeUInt8(&status, r) != nil {
			continue
		}
		var msg string
		if serialize.DeserializeString(&msg, r) != nil {
			continue
		}
		msgs = append(msgs, msg)
	}
	return msgs
}

func (c *recordingConn) sentCloseWith(needle string) bool {
	for _, m := range c.closeMessages() {
		if strings.Contains(m, needle) {
			return true
		}
	}
	return false
}

// blockingStreamService is a minimal streaming stub whose handler blocks, so an
// opened stream stays registered for the duration of the test.
type blockingStreamService struct {
	block chan struct{}
}

func (s *blockingStreamService) HandleWrapper(context.Context, []Middleware, uint64, *serialize.Reader) []byte {
	return nil
}

func (s *blockingStreamService) HandleStreamWrapper(ctx context.Context, stream *ServerStream, methodID uint64) error {
	<-s.block
	return nil
}

// openFrameReader builds an OPEN frame and returns a reader positioned just past
// the prefix, matching how handleConnection hands frames to handleStreamFrame.
func openFrameReader(t *testing.T, streamID, serviceID, methodID uint64) *serialize.Reader {
	t.Helper()
	bs := serializeStreamOpen(context.Background(), streamID, serviceID, methodID, 0)
	r := serialize.NewReader(bs)
	var prefix [16]byte
	require.NoError(t, DeserializePrefix(&prefix, r))
	return r
}

// TestServerRejectsDuplicateStreamID verifies a second OPEN reusing a live
// stream id is rejected with a CLOSE(error) rather than orphaning the existing
// stream.
func TestServerRejectsDuplicateStreamID(t *testing.T) {
	const serviceID, methodID = uint64(42), uint64(7)

	svc := &blockingStreamService{block: make(chan struct{})}
	defer close(svc.block)

	server := NewServer(ServerConfig{})
	server.RegisterServer(serviceID, "fake", svc)

	conn := &recordingConn{}
	sc := newServerConn(conn, 0)
	cs := sc.streams
	defer cs.terminateAll(errors.New("test done"))

	// First OPEN registers the stream (its handler blocks, keeping it live).
	server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
	require.NotNil(t, cs.get(1), "first OPEN should register the stream")

	// Second OPEN reusing id 1 must be rejected and must not displace the first.
	server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
	require.NotNil(t, cs.get(1), "duplicate OPEN must not orphan the existing stream")
	require.True(t, conn.sentCloseWith("duplicate stream id"),
		"server should reject a duplicate stream id with a CLOSE(error)")
}

// TestServerEnforcesMaxConcurrentStreams verifies the per-connection cap rejects
// an OPEN beyond the limit with a CLOSE(error).
func TestServerEnforcesMaxConcurrentStreams(t *testing.T) {
	const serviceID, methodID = uint64(42), uint64(7)

	svc := &blockingStreamService{block: make(chan struct{})}
	defer close(svc.block)

	server := NewServer(ServerConfig{MaxConcurrentStreams: 1})
	server.RegisterServer(serviceID, "fake", svc)

	conn := &recordingConn{}
	sc := newServerConn(conn, 0)
	cs := sc.streams
	defer cs.terminateAll(errors.New("test done"))

	server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
	require.NotNil(t, cs.get(1))

	// Second distinct stream exceeds the cap of 1.
	server.handleStreamFrame(sc, openFrameReader(t, 2, serviceID, methodID))
	require.Nil(t, cs.get(2), "stream beyond the cap must not be registered")
	require.True(t, conn.sentCloseWith("max concurrent streams exceeded"),
		"server should reject an over-cap stream with a CLOSE(error)")
}

// recvAfterReturnService's handler leaves a goroutine blocked in Recv and
// returns without waiting for it: the shape of a handler whose send side ends
// first while a separate receive loop is still parked.
type recvAfterReturnService struct {
	recvErr chan error
}

func (s *recvAfterReturnService) HandleWrapper(context.Context, []Middleware, uint64, *serialize.Reader) []byte {
	return nil
}

func (s *recvAfterReturnService) HandleStreamWrapper(ctx context.Context, stream *ServerStream, methodID uint64) error {
	go func() {
		_, err := stream.Recv()
		s.recvErr <- err
	}()
	return nil
}

// TestServerStreamRecvUnblocksWhenHandlerReturns verifies that once a stream's
// handler returns, a Recv still pending on that stream returns ErrStreamClosed
// instead of blocking forever (the stream is already deregistered, so no later
// frame could ever wake it).
func TestServerStreamRecvUnblocksWhenHandlerReturns(t *testing.T) {
	const serviceID, methodID = uint64(42), uint64(7)

	svc := &recvAfterReturnService{recvErr: make(chan error, 1)}

	server := NewServer(ServerConfig{})
	server.RegisterServer(serviceID, "fake", svc)

	conn := &recordingConn{}
	sc := newServerConn(conn, 0)
	defer sc.streams.terminateAll(errors.New("test done"))

	server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))

	select {
	case err := <-svc.recvErr:
		require.ErrorIs(t, err, ErrStreamClosed)
	case <-time.After(2 * time.Second):
		t.Fatal("Recv is still blocked after the stream handler returned")
	}
}

// funcStreamService runs a function as its stream handler, passing the 1-based
// number of the stream.
type funcStreamService struct {
	started atomic.Int64
	running atomic.Int64
	handler func(n int64, stream *ServerStream) error
}

func (s *funcStreamService) HandleWrapper(context.Context, []Middleware, uint64, *serialize.Reader) []byte {
	return nil
}

func (s *funcStreamService) HandleStreamWrapper(ctx context.Context, stream *ServerStream, methodID uint64) error {
	s.running.Add(1)
	defer s.running.Add(-1)
	return s.handler(s.started.Add(1), stream)
}

// closeFrameReader is openFrameReader for a client's CLOSE (cancel) frame.
func closeFrameReader(t *testing.T, streamID uint64) *serialize.Reader {
	t.Helper()
	r := serialize.NewReader(serializeStreamClose(streamID, StreamStatusError, "cancelled"))
	var prefix [16]byte
	require.NoError(t, DeserializePrefix(&prefix, r))
	return r
}

func handlerCount(cs *connStreams) int {
	cs.mu.Lock()
	defer cs.mu.Unlock()
	return cs.handlers
}

// TestStreamIDReuseKeepsNewStream: a client may reuse the id of a stream it
// cancelled. When the cancelled stream's handler finally returns, it must not
// deregister the new stream, whose handler would then never learn that the
// connection dropped.
func TestStreamIDReuseKeepsNewStream(t *testing.T) {
	const serviceID, methodID = uint64(42), uint64(7)

	release := make(chan struct{})
	second := make(chan error, 1)
	svc := &funcStreamService{handler: func(n int64, stream *ServerStream) error {
		if n == 1 {
			<-release // slow to notice the cancellation
			return nil
		}
		_, err := stream.Recv()
		second <- err
		return err
	}}
	server := NewServer(ServerConfig{})
	server.RegisterServer(serviceID, "fake", svc)
	sc := newServerConn(&recordingConn{}, 0)
	cs := sc.streams

	server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
	require.Eventually(t, func() bool { return svc.started.Load() == 1 }, 2*time.Second, time.Millisecond)
	server.handleStreamFrame(sc, closeFrameReader(t, 1))
	server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
	require.Eventually(t, func() bool { return svc.started.Load() == 2 }, 2*time.Second, time.Millisecond)
	reused := cs.get(1)
	require.NotNil(t, reused)

	close(release)
	require.Eventually(t, func() bool { return handlerCount(cs) == 1 }, 2*time.Second, time.Millisecond,
		"the cancelled stream's handler should have finished")
	assert.Same(t, reused, cs.get(1), "the finished handler deregistered the stream that reused its id")

	// The connection drops: the new stream's handler must be told.
	cs.terminateAll(ErrConnectionClosed)
	select {
	case err := <-second:
		assert.ErrorIs(t, err, ErrConnectionClosed)
	case <-time.After(2 * time.Second):
		t.Fatal("the handler of the reused stream id outlived its connection")
	}
}

// TestMaxConcurrentStreamsCountsRunningHandlers: cancelling a stream does not
// free its slot until the handler returns, so a client that opens and cancels in
// a loop cannot run more handlers than the cap allows.
func TestMaxConcurrentStreamsCountsRunningHandlers(t *testing.T) {
	const serviceID, methodID, limit = uint64(42), uint64(7), 2

	release := make(chan struct{})
	svc := &funcStreamService{handler: func(int64, *ServerStream) error {
		<-release
		return nil
	}}
	server := NewServer(ServerConfig{MaxConcurrentStreams: limit})
	server.RegisterServer(serviceID, "fake", svc)
	conn := &recordingConn{}
	sc := newServerConn(conn, 0)
	cs := sc.streams

	const attempts = 100
	for id := uint64(1); id <= attempts; id++ {
		server.handleStreamFrame(sc, openFrameReader(t, id, serviceID, methodID))
		server.handleStreamFrame(sc, closeFrameReader(t, id))
	}
	require.Eventually(t, func() bool { return svc.running.Load() >= limit }, 2*time.Second, time.Millisecond)
	assert.Equal(t, limit, handlerCount(cs))
	assert.Len(t, conn.closeMessages(), attempts-limit, "every stream over the cap should be rejected")
	assert.True(t, conn.sentCloseWith("max concurrent streams exceeded"))

	// Once the handlers return the slots are free again.
	close(release)
	require.Eventually(t, func() bool { return handlerCount(cs) == 0 }, 2*time.Second, time.Millisecond)
	assert.Equal(t, int64(limit), svc.started.Load(), "a rejected stream must not run its handler")
	server.handleStreamFrame(sc, openFrameReader(t, attempts+1, serviceID, methodID))
	require.Eventually(t, func() bool { return svc.started.Load() == limit+1 }, 2*time.Second, time.Millisecond)
}

// gatedConn is a recordingConn whose writes block until released, as they do when
// the client has stopped reading.
type gatedConn struct {
	recordingConn
	writing chan struct{} // receives as each write starts
	release chan error    // each value ends one write, with that result
}

func (c *gatedConn) Send(data []byte, serviceID uint64) error {
	_ = c.recordingConn.Send(data, serviceID)
	c.writing <- struct{}{}
	return <-c.release
}

// TestStreamAtCapWaitsForCloseBeingWritten: a client at the cap may open another
// stream as soon as it reads a CLOSE, before the server's write of that CLOSE has
// returned. The new stream must be served, not rejected; but not until the write
// ends, or a client that never reads could pile up any number of them.
func TestStreamAtCapWaitsForCloseBeingWritten(t *testing.T) {
	const serviceID, methodID = uint64(42), uint64(7)

	for name, writeResult := range map[string]error{"written": nil, "write failed": ErrConnectionClosed} {
		t.Run(name, func(t *testing.T) {
			svc := &funcStreamService{handler: func(int64, *ServerStream) error { return nil }}
			server := NewServer(ServerConfig{MaxConcurrentStreams: 1})
			server.RegisterServer(serviceID, "fake", svc)
			conn := &gatedConn{writing: make(chan struct{}, 2), release: make(chan error)}
			sc := newServerConn(conn, 0)

			server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
			<-conn.writing // the first stream's CLOSE

			open := openFrameReader(t, 2, serviceID, methodID)
			go server.handleStreamFrame(sc, open)
			select {
			case <-conn.writing:
				t.Fatalf("the second stream was answered before the first CLOSE was written: %q", conn.closeMessages())
			case <-time.After(50 * time.Millisecond):
			}
			assert.Equal(t, int64(1), svc.started.Load())

			conn.release <- writeResult
			select {
			case <-conn.writing: // the second stream's CLOSE
			case <-time.After(3 * time.Second):
				t.Fatal("the second stream was never served")
			}
			conn.release <- nil
			assert.Equal(t, int64(2), svc.started.Load())
			assert.Equal(t, []string{"", ""}, conn.closeMessages(), "both streams should end cleanly")
		})
	}
}

// TestStreamPanicClosesStream: a panic in a stream handler or its middleware
// ends that stream with an error and is reported, but does not take down the
// process or the connection's other streams.
func TestStreamPanicClosesStream(t *testing.T) {
	const serviceID, methodID = uint64(42), uint64(7)

	for _, where := range []string{"handler", "middleware"} {
		t.Run(where, func(t *testing.T) {
			reported := make(chan string, 1)
			server := NewServer(ServerConfig{ErrHandler: func(err error) { reported <- err.Error() }})
			svc := &funcStreamService{handler: func(n int64, stream *ServerStream) error {
				if where == "handler" && n == 1 {
					panic("secret detail")
				}
				return nil
			}}
			var opens atomic.Int64
			server.Middleware(func(ctx context.Context, req Message, next Handler) (Message, error) {
				if where == "middleware" && opens.Add(1) == 1 {
					panic("secret detail")
				}
				return next(ctx, req)
			})
			server.RegisterServer(serviceID, "fake", svc)
			conn := &recordingConn{}
			sc := newServerConn(conn, 0)

			server.handleStreamFrame(sc, openFrameReader(t, 1, serviceID, methodID))
			require.Eventually(t, func() bool { return handlerCount(sc.streams) == 0 }, 2*time.Second, time.Millisecond)
			assert.Equal(t, []string{"internal server error"}, conn.closeMessages(),
				"the client should get one CLOSE, without the panic's details")
			assert.Nil(t, sc.streams.get(1))
			select {
			case msg := <-reported:
				assert.Contains(t, msg, "secret detail")
				assert.Contains(t, msg, "stream_server_test.go", "the report should include the panic's stack")
			case <-time.After(2 * time.Second):
				t.Fatal("the panic was not reported")
			}

			// The connection still serves streams.
			server.handleStreamFrame(sc, openFrameReader(t, 2, serviceID, methodID))
			require.Eventually(t, func() bool { return len(conn.closeMessages()) == 2 }, 2*time.Second, time.Millisecond)
			assert.Equal(t, "", conn.closeMessages()[1], "the second stream should end cleanly")
		})
	}
}
