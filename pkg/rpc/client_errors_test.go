package rpc

import (
	"context"
	"errors"
	"io"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/kbirk/scg/pkg/serialize"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

// newPipeClient returns a client connected to s over in-memory pipes.
func newPipeClient(t *testing.T, s *Server) *Client {
	t.Helper()
	c := NewClient(ClientConfig{Transport: &pipeTransport{server: s}})
	t.Cleanup(func() { c.Close() })
	return c
}

// clientConn returns the client's current connection.
func clientConn(t *testing.T, c *Client) *memConn {
	t.Helper()
	c.mu.Lock()
	defer c.mu.Unlock()
	require.NotNil(t, c.conn)
	return c.conn.(*memConn)
}

func openStreams(c *Client) int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.streams)
}

func waitErr(t *testing.T, ch <-chan error, what string) error {
	t.Helper()
	select {
	case err := <-ch:
		return err
	case <-time.After(3 * time.Second):
		t.Fatalf("timed out waiting for %s", what)
		return nil
	}
}

// ----------------------------------------------------------------------------
// Server rejections match their sentinels
// ----------------------------------------------------------------------------

func TestServerRejectionsMatchSentinels(t *testing.T) {
	started := make(chan struct{}, 2)
	release := make(chan struct{})
	s := NewServer(ServerConfig{Transport: nopServerTransport{}, MaxConcurrentRequests: 1})
	s.RegisterServer(1, "echo", &echoStub{hook: func(context.Context) {
		started <- struct{}{}
		<-release
	}})
	s.RegisterServer(2, "stream", &funcStreamService{handler: func(int64, *ServerStream) error { return nil }})
	c := newPipeClient(t, s)
	ctx := context.Background()

	// One request running and one queued: the next is turned away.
	admitted := make(chan error, 2)
	for i := 0; i < 2; i++ {
		go func() { _, err := echoCall(c, ctx, "x"); admitted <- err }()
	}
	<-started
	require.Eventually(t, func() bool { return queuedRequests(s) == 1 }, 2*time.Second, time.Millisecond)
	_, err := echoCall(c, ctx, "x")
	assert.ErrorIs(t, err, ErrServerBusy)
	assert.NotErrorIs(t, err, ErrServerShuttingDown)
	assert.EqualError(t, err, "server busy")

	// Shutdown drains the two admitted requests and rejects anything new.
	shutdown := make(chan error, 1)
	go func() { shutdown <- s.Shutdown(ctx) }()
	require.Eventually(t, s.shuttingDown.Load, 2*time.Second, time.Millisecond)
	_, err = echoCall(c, ctx, "x")
	assert.ErrorIs(t, err, ErrServerShuttingDown)
	assert.EqualError(t, err, "server shutting down")

	stream, err := c.OpenStream(ctx, 2, 1)
	require.NoError(t, err)
	_, err = stream.Recv()
	assert.ErrorIs(t, err, ErrServerShuttingDown)
	assert.EqualError(t, err, "server shutting down")

	close(release)
	assert.NoError(t, waitErr(t, admitted, "the first admitted call"))
	assert.NoError(t, waitErr(t, admitted, "the second admitted call"))
	assert.NoError(t, waitErr(t, shutdown, "Shutdown"))
}

// TestHandlerErrorsDoNotMatchSentinels: ErrServerBusy tells the caller that the
// request did not run. A handler that passes on such an error from elsewhere has
// run, so its caller must not see a match.
func TestHandlerErrorsDoNotMatchSentinels(t *testing.T) {
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", &echoStub{})
	s.RegisterServer(2, "stream", &funcStreamService{handler: func(int64, *ServerStream) error { return ErrServerBusy }})
	fail := func(ctx context.Context, req Message, next Handler) (Message, error) {
		if _, ok := req.(*rawMsg); ok {
			return nil, ErrServerBusy
		}
		return next(ctx, req)
	}
	s.Middleware(fail)
	c := newPipeClient(t, s)

	_, err := echoCall(c, context.Background(), "x")
	assert.EqualError(t, err, "server busy")
	assert.NotErrorIs(t, err, ErrServerBusy)

	stream, err := c.OpenStream(context.Background(), 2, 1)
	require.NoError(t, err)
	_, err = stream.Recv()
	assert.EqualError(t, err, "server busy")
	assert.NotErrorIs(t, err, ErrServerBusy)
}

// TestErrorCodeIsOptional: the padding at the end of an error response without a
// code (from a handler, or any older server) must never be taken for one, and a
// client that predates the codes can still read a response that has one. The
// request id and message shift where the final byte's padding falls.
func TestErrorCodeIsOptional(t *testing.T) {
	c := NewClient(ClientConfig{})
	receive := func(frame []byte) error {
		r := serialize.NewReader(frame)
		var prefix [16]byte
		require.NoError(t, DeserializePrefix(&prefix, r))
		var id uint64
		require.NoError(t, serialize.DeserializeUInt64(&id, r))
		ch := make(chan callResult, 1)
		ch <- callResult{reader: r}
		_, err := c.receiveMessage(context.Background(), &pendingCall{requestID: id, result: ch})
		return err
	}
	for _, id := range []uint64{0, 1, 200, 1 << 20, 1 << 40, 1<<64 - 1} {
		for n := 0; n < 40; n++ {
			msg := strings.Repeat("\xff", n)
			err := receive(RespondWithError(id, errors.New(msg)))
			require.EqualError(t, err, msg)
			require.Nil(t, errors.Unwrap(err), "id %d, %d-byte message: found a code where there is none", id, n)

			coded := respondWithErrorCode(id, errors.New(msg), ErrorCodeServerBusy)
			err = receive(coded)
			require.EqualError(t, err, msg)
			require.ErrorIs(t, err, ErrServerBusy)

			old := decodeResponse(t, coded) // reads what an older client does
			require.True(t, old.isError)
			require.Equal(t, msg, old.errMsg)

			// A code from a newer server is a plain error.
			err = receive(respondWithErrorCode(id, errors.New(msg), 0x7f))
			require.EqualError(t, err, msg)
			require.Nil(t, errors.Unwrap(err))
		}
	}
}

// ----------------------------------------------------------------------------
// Calls in flight when the connection goes away
// ----------------------------------------------------------------------------

// TestInFlightCallReportsWhyConnectionEnded: a call whose connection goes away
// fails with the reason, as streams do, not with an unrelated internal error.
func TestInFlightCallReportsWhyConnectionEnded(t *testing.T) {
	boom := errors.New("boom")
	cases := []struct {
		name   string
		end    func(c *Client, conn *memConn)
		check  func(t *testing.T, err error)
		config ClientConfig
	}{
		{
			name:  "closed by server",
			end:   func(_ *Client, conn *memConn) { conn.peer.Close() },
			check: func(t *testing.T, err error) { assert.ErrorIs(t, err, ErrConnectionClosed) },
		},
		{
			name:  "closed by client",
			end:   func(c *Client, _ *memConn) { c.Close() },
			check: func(t *testing.T, err error) { assert.ErrorIs(t, err, ErrConnectionClosed) },
		},
		{
			name: "connection error",
			end: func(c *Client, _ *memConn) {
				c.mu.Lock()
				gen := c.connGen
				c.mu.Unlock()
				c.handleError(gen, boom)
			},
			check: func(t *testing.T, err error) {
				assert.ErrorIs(t, err, boom)
				assert.False(t, IsConnectionClosed(err), "a failure is not a clean close")
			},
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			started := make(chan struct{})
			release := make(chan struct{})
			defer close(release)
			s := NewServer(ServerConfig{})
			s.RegisterServer(1, "echo", &echoStub{hook: func(context.Context) {
				close(started)
				<-release
			}})
			c := newPipeClient(t, s)

			result := make(chan error, 1)
			go func() { _, err := echoCall(c, context.Background(), "x"); result <- err }()
			<-started
			tc.end(c, clientConn(t, c))
			tc.check(t, waitErr(t, result, "the call to fail"))
		})
	}
}

// ----------------------------------------------------------------------------
// Stream cancellation
// ----------------------------------------------------------------------------

// TestStreamContextEndsStreamOnServer: when a stream's context is done, its
// handler must be told even if the client never calls Recv.
func TestStreamContextEndsStreamOnServer(t *testing.T) {
	cases := []struct {
		name string
		ctx  func() (context.Context, context.CancelFunc)
		want error
	}{
		{"cancelled", func() (context.Context, context.CancelFunc) {
			return context.WithCancel(context.Background())
		}, context.Canceled},
		{"cancelled before opening", func() (context.Context, context.CancelFunc) {
			ctx, cancel := context.WithCancel(context.Background())
			cancel()
			return ctx, cancel
		}, context.Canceled},
		{"deadline", func() (context.Context, context.CancelFunc) {
			return context.WithTimeout(context.Background(), 50*time.Millisecond)
		}, context.DeadlineExceeded},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			ended := make(chan error, 1)
			svc := &funcStreamService{handler: func(_ int64, stream *ServerStream) error {
				_, err := stream.Recv()
				<-stream.Context().Done()
				ended <- err
				return err
			}}
			s := NewServer(ServerConfig{})
			s.RegisterServer(2, "stream", svc)
			s.RegisterServer(1, "echo", &echoStub{})
			c := newPipeClient(t, s)
			_, err := echoCall(c, context.Background(), "connect")
			require.NoError(t, err)

			ctx, cancel := tc.ctx()
			defer cancel()
			stream, err := c.OpenStream(ctx, 2, 1)
			require.NoError(t, err)
			require.Eventually(t, func() bool { return svc.started.Load() == 1 }, 2*time.Second, time.Millisecond)
			if tc.want == context.Canceled {
				cancel()
			}

			err = waitErr(t, ended, "the server's handler to be told")
			require.Error(t, err)
			assert.NotErrorIs(t, err, io.EOF, "a cancelled stream must not look finished to the handler")
			assert.ErrorIs(t, stream.Send(&rawMsg{}), ErrStreamClosed)
			_, err = stream.Recv()
			assert.ErrorIs(t, err, tc.want)
			require.Eventually(t, func() bool { return openStreams(c) == 0 }, 2*time.Second, time.Millisecond)

			// The connection is unaffected.
			_, err = echoCall(c, context.Background(), "still here")
			assert.NoError(t, err)
		})
	}
}

// TestStreamCancelIsImmediate: as soon as the context is cancelled, before the
// watch has run, the client sends nothing that could make the stream look alive
// or finished.
func TestStreamCancelIsImmediate(t *testing.T) {
	clientEnd, serverEnd := memPipe()
	ctx, cancel := context.WithCancel(context.Background())
	stream := newClientStream(NewClient(ClientConfig{}), clientEnd, ctx, 1, 1, 0, 0) // no watch
	cancel()
	assert.ErrorIs(t, stream.Send(&rawMsg{}), ErrStreamClosed)
	assert.NoError(t, stream.CloseSend())
	assert.Empty(t, serverEnd.in, "nothing may be sent on a cancelled stream")
}

// TestStreamCancelSendsOneClose: Recv and the watch both see the cancellation,
// but the server is told once; and a stream that already ended is not cancelled.
func TestStreamCancelSendsOneClose(t *testing.T) {
	finish := make(chan struct{})
	svc := &funcStreamService{handler: func(n int64, stream *ServerStream) error {
		if n == 1 {
			<-stream.Context().Done()
			return nil
		}
		<-finish
		return nil
	}}
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", &echoStub{})
	s.RegisterServer(2, "stream", svc)
	c := newPipeClient(t, s)
	_, err := echoCall(c, context.Background(), "connect")
	require.NoError(t, err)

	var closes atomic.Int32
	conn := clientConn(t, c)
	conn.sendHook = func(b []byte) error {
		r := serialize.NewReader(b)
		var prefix [16]byte
		var id uint64
		var kind uint8
		if DeserializePrefix(&prefix, r) == nil && prefix == StreamPrefix &&
			serialize.DeserializeUInt64(&id, r) == nil && serialize.DeserializeUInt8(&kind, r) == nil && kind == StreamFrameClose {
			closes.Add(1)
		}
		return conn.rawSend(b)
	}

	ctx, cancel := context.WithCancel(context.Background())
	stream, err := c.OpenStream(ctx, 2, 1)
	require.NoError(t, err)
	got := make(chan error, 4)
	for i := 0; i < cap(got); i++ {
		go func() { _, err := stream.Recv(); got <- err }()
	}
	cancel()
	for i := 0; i < cap(got); i++ {
		assert.ErrorIs(t, waitErr(t, got, "Recv"), context.Canceled)
	}
	require.Eventually(t, func() bool { return openStreams(c) == 0 && closes.Load() > 0 }, 2*time.Second, time.Millisecond)

	// The second stream ends normally; cancelling its context then does nothing.
	ctx, cancel = context.WithCancel(context.Background())
	stream, err = c.OpenStream(ctx, 2, 1)
	require.NoError(t, err)
	close(finish)
	_, err = stream.Recv()
	require.ErrorIs(t, err, io.EOF)
	cancel()
	time.Sleep(50 * time.Millisecond)
	assert.Equal(t, int32(1), closes.Load(), "only the cancelled stream should be closed, once")
}

// TestStreamEndReleasesContext: a finished stream must not stay reachable from a
// long-lived context, whichever way it ended.
func TestStreamEndReleasesContext(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	s := NewServer(ServerConfig{})
	s.RegisterServer(2, "stream", &funcStreamService{handler: func(int64, *ServerStream) error { return nil }})
	c := newPipeClient(t, s)
	for i := 0; i < 20; i++ {
		stream, err := c.OpenStream(ctx, 2, 1) // the CLOSE may beat watchContext
		require.NoError(t, err)
		_, err = stream.Recv()
		require.ErrorIs(t, err, io.EOF)
		// Calling stop reports whether the watch was still in place.
		stream.mu.Lock()
		stop := stream.stopWatch
		stream.mu.Unlock()
		require.False(t, stop != nil && stop(), "stream %d still watches the context", i)
	}
}

// ----------------------------------------------------------------------------
// Oversized OPEN
// ----------------------------------------------------------------------------

// TestOversizedOpenStreamKeepsConnection: opening a stream whose metadata is
// over the send limit fails that open only, like an oversized call. It must not
// drop the connection that other calls and streams share.
func TestOversizedOpenStreamKeepsConnection(t *testing.T) {
	started := make(chan struct{})
	release := make(chan struct{})
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", &echoStub{hook: func(context.Context) {
		close(started)
		<-release
	}})
	tr := &pipeTransport{server: s}
	var reported atomic.Int32
	c := NewClient(ClientConfig{Transport: tr, ErrHandler: func(error) { reported.Add(1) }})
	defer c.Close()

	inFlight := make(chan error, 1)
	go func() { _, err := echoCall(c, context.Background(), "x"); inFlight <- err }()
	<-started

	conn := clientConn(t, c)
	conn.sendHook = func(b []byte) error {
		if len(b) > 1024 {
			return NewMessageSizeError(uint64(len(b)), 1024, "send")
		}
		return conn.rawSend(b)
	}
	md := NewMetadata()
	md.PutBytes("big", make([]byte, 4096))
	stream, err := c.OpenStream(NewContextWithMetadata(context.Background(), md), 2, 1)
	assert.Nil(t, stream)
	assert.ErrorIs(t, err, ErrMessageTooLarge)
	assert.Zero(t, openStreams(c))
	assert.Zero(t, reported.Load(), "a caller's oversized message is not a connection error")

	close(release)
	assert.NoError(t, waitErr(t, inFlight, "the call sharing the connection"))
	assert.Equal(t, int32(1), tr.dials.Load(), "the connection should have been kept")
}
