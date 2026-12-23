package rpc

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"math"
	"sync/atomic"
	"testing"
	"time"

	"github.com/kbirk/scg/pkg/serialize"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

// Deadlines and cancellation of a call reach the server's handler.

// readContext encodes ctx as a request does and decodes it as the server does.
func readContext(t *testing.T, ctx context.Context) (context.Context, time.Duration) {
	t.Helper()
	bits := BitSizeContext(ctx)
	w := serialize.NewWriter(serialize.BitsToBytes(bits))
	SerializeContext(w, ctx)
	require.Equal(t, serialize.BitsToBytes(bits), len(w.Bytes()), "BitSizeContext must match what is written")
	out := context.Background()
	info, err := deserializeContext(&out, serialize.NewReader(w.Bytes()))
	require.NoError(t, err)
	return out, info.timeout
}

func openRequests(s *Server) int {
	s.mu.Lock()
	defer s.mu.Unlock()
	n := 0
	for sc := range s.conns {
		sc.reqMu.Lock()
		n += len(sc.requests)
		sc.reqMu.Unlock()
	}
	return n
}

func TestContextCarriesDeadline(t *testing.T) {
	md := NewMetadata()
	md.PutString("token", "abc")
	withMetadata := NewContextWithMetadata(context.Background(), md)

	for _, tc := range []struct {
		name string
		ctx  context.Context
	}{{"no metadata", context.Background()}, {"metadata", withMetadata}} {
		t.Run(tc.name, func(t *testing.T) {
			plain, timeout := readContext(t, tc.ctx)
			assert.Zero(t, timeout, "no deadline must stay no deadline")

			ctx, cancel := context.WithTimeout(tc.ctx, time.Minute)
			defer cancel()
			got, timeout := readContext(t, ctx)
			assert.LessOrEqual(t, timeout, time.Minute)
			assert.Greater(t, timeout, 55*time.Second)

			// The entry that carries it is not visible as metadata.
			assert.Equal(t, GetMetadataFromContext(plain), GetMetadataFromContext(got))
			if tc.ctx == withMetadata {
				token, ok, err := GetMetadataFromContext(got).GetString("token")
				require.NoError(t, err)
				require.True(t, ok)
				assert.Equal(t, "abc", token)
			} else {
				assert.Nil(t, GetMetadataFromContext(got))
			}

			// A deadline in the past still counts as one.
			past, cancel := context.WithDeadline(tc.ctx, time.Now().Add(-time.Hour))
			defer cancel()
			_, timeout = readContext(t, past)
			assert.Equal(t, time.Microsecond, timeout)
		})
	}
}

// TestContextTimeoutEncoding pins the wire format, which the C++ runtime shares,
// and checks that values no peer of ours sends do no harm.
func TestContextTimeoutEncoding(t *testing.T) {
	assert.Equal(t, "scg-timeout", timeoutKey)

	read := func(val []byte) (context.Context, time.Duration) {
		w := serialize.NewWriter(256)
		serialize.SerializeUInt32(w, 2)
		serializeEntry(w, timeoutKey, val)
		serializeEntry(w, "other", []byte("kept"))
		out := context.Background()
		info, err := deserializeContext(&out, serialize.NewReader(w.Bytes()))
		require.NoError(t, err)
		return out, info.timeout
	}
	le := func(us uint64) []byte { return binary.LittleEndian.AppendUint64(nil, us) }

	for _, tc := range []struct {
		name string
		val  []byte
		want time.Duration
	}{
		{"3 seconds", []byte{0xc0, 0xc6, 0x2d, 0, 0, 0, 0, 0}, 3 * time.Second},
		{"largest", le(uint64(math.MaxInt64 / time.Microsecond)), math.MaxInt64 / time.Microsecond * time.Microsecond},
		{"zero", le(0), 0},
		{"too large", le(uint64(math.MaxInt64/time.Microsecond) + 1), 0},
		{"all ones", le(math.MaxUint64), 0},
		{"empty", nil, 0},
		{"short", []byte{1, 2, 3}, 0},
		{"long", make([]byte, 9), 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			ctx, timeout := read(tc.val)
			assert.Equal(t, tc.want, timeout)
			md := GetMetadataFromContext(ctx)
			require.NotNil(t, md)
			assert.Equal(t, map[string][]byte{"other": []byte("kept")}, md.vals, "the reserved key must not reach the service")
		})
	}

	// An application cannot send the reserved key by accident.
	md := NewMetadata()
	md.PutBytes(timeoutKey, le(1))
	got, timeout := readContext(t, NewContextWithMetadata(context.Background(), md))
	assert.Zero(t, timeout)
	assert.Nil(t, GetMetadataFromContext(got))
}

func TestTimeoutIsRoundedUp(t *testing.T) {
	for left, want := range map[time.Duration]uint64{
		-time.Second:           1,
		0:                      1,
		1:                      1,
		time.Microsecond:       1,
		time.Microsecond + 1:   2,
		3 * time.Second:        3_000_000,
		3*time.Second - 1:      3_000_000,
		math.MaxInt64:          math.MaxInt64/1000 + 1,
		math.MaxInt64 - 807:    math.MaxInt64 / 1000,
		time.Millisecond + 999: 1001,
	} {
		assert.Equal(t, want, timeoutMicros(left), "%d ns", left)
	}
}

func TestHandlerSeesDeadline(t *testing.T) {
	type seen struct {
		left time.Duration
		ok   bool
	}
	got := make(chan seen, 1)
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", &echoStub{hook: func(ctx context.Context) {
		deadline, ok := ctx.Deadline()
		got <- seen{time.Until(deadline), ok}
	}})
	c := newPipeClient(t, s)

	_, err := echoCall(c, context.Background(), "x")
	require.NoError(t, err)
	assert.False(t, (<-got).ok, "a call without a deadline must not get one")

	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	_, err = echoCall(c, ctx, "x")
	require.NoError(t, err)
	d := <-got
	require.True(t, d.ok)
	assert.LessOrEqual(t, d.left, time.Minute)
	assert.Greater(t, d.left, 55*time.Second)
}

// TestCallEndReachesHandler: when the caller stops waiting, whatever the reason,
// the handler's context ends too, and other calls on the connection carry on.
func TestCallEndReachesHandler(t *testing.T) {
	for _, tc := range []struct {
		name string
		ctx  func() (context.Context, context.CancelFunc)
		want error
	}{
		{"cancelled", func() (context.Context, context.CancelFunc) {
			return context.WithCancel(context.Background())
		}, context.Canceled},
		{"cancelled before its deadline", func() (context.Context, context.CancelFunc) {
			return context.WithTimeout(context.Background(), time.Hour)
		}, context.Canceled},
		{"deadline", func() (context.Context, context.CancelFunc) {
			return context.WithTimeout(context.Background(), 50*time.Millisecond)
		}, context.DeadlineExceeded},
	} {
		t.Run(tc.name, func(t *testing.T) {
			started := make(chan context.Context, 2)
			release := make(chan struct{})
			returned := make(chan struct{})
			handlerErr := make(chan error, 2)
			s := NewServer(ServerConfig{})
			s.RegisterServer(1, "echo", &echoStub{hook: func(ctx context.Context) {
				started <- ctx
				select {
				case <-ctx.Done():
				case <-release:
				}
				handlerErr <- ctx.Err()
				if ctx.Err() != nil {
					<-returned // or the reply could beat the caller's own timer
				}
			}})
			c := newPipeClient(t, s)

			// A bystander on the same connection.
			bystander := make(chan error, 1)
			go func() {
				_, err := echoCall(c, context.Background(), "bystander")
				bystander <- err
			}()
			<-started

			ctx, cancel := tc.ctx()
			defer cancel()
			callErr := make(chan error, 1)
			go func() {
				_, err := echoCall(c, ctx, "x")
				callErr <- err
			}()
			<-started
			if tc.want == context.Canceled {
				cancel()
			}
			assert.Equal(t, tc.want, waitErr(t, callErr, "the call to return"))
			close(returned)
			assert.Equal(t, tc.want, waitErr(t, handlerErr, "the handler's context to end"))

			close(release)
			assert.NoError(t, waitErr(t, handlerErr, "the bystander's handler"), "another call's context ended")
			assert.NoError(t, waitErr(t, bystander, "the bystander"))
			require.Eventually(t, func() bool { return openRequests(s) == 0 }, 2*time.Second, time.Millisecond, "finished requests must be forgotten")
		})
	}
}

// lateTimer is a context whose deadline passes without its timer firing, as
// happens for a moment on a busy machine.
type lateTimer struct {
	context.Context
	deadline time.Time
}

func (l lateTimer) Deadline() (time.Time, bool) { return l.deadline, true }

// TestServerFailsCallAtDeadlineFirst: the caller gets its context's error even if
// the server, which knows the deadline, was quicker to notice that it has passed.
func TestServerFailsCallAtDeadlineFirst(t *testing.T) {
	s := NewServer(ServerConfig{})
	untilDone := func(ctx context.Context) error {
		<-ctx.Done()
		return fmt.Errorf("query failed: %w", ctx.Err())
	}
	s.RegisterServer(1, "unary", &failingStub{untilDone})
	s.RegisterServer(2, "stream", &funcStreamService{handler: func(_ int64, stream *ServerStream) error {
		return untilDone(stream.Context())
	}})
	c := newPipeClient(t, s)
	within := func(d time.Duration) context.Context {
		return lateTimer{context.Background(), time.Now().Add(d)}
	}

	_, err := echoCall(c, within(50*time.Millisecond), "x")
	assert.Equal(t, context.DeadlineExceeded, err)
	stream, err := c.OpenStream(within(50*time.Millisecond), 2, 1)
	require.NoError(t, err)
	_, err = stream.Recv()
	assert.Equal(t, context.DeadlineExceeded, err)

	// An error that arrives in time is passed on.
	s.RegisterServer(3, "failing", &failingStub{func(context.Context) error { return errors.New("no such user") }})
	_, err = c.Call(within(time.Hour), 3, 1, &rawMsg{})
	assert.EqualError(t, err, "no such user")
}

// failingStub answers every request with the error that fail returns.
type failingStub struct {
	fail func(ctx context.Context) error
}

func (s *failingStub) HandleWrapper(ctx context.Context, _ []Middleware, requestID uint64, _ *serialize.Reader) []byte {
	return RespondWithError(requestID, s.fail(ctx))
}

// TestAbandonedRequestIsNotRun: a request that was cancelled, or whose deadline
// passed, while it waited its turn never reaches the handler.
func TestAbandonedRequestIsNotRun(t *testing.T) {
	var ran atomic.Int32
	started := make(chan struct{}, 4)
	release := make(chan struct{})
	s := NewServer(ServerConfig{MaxConcurrentRequests: 2})
	s.RegisterServer(1, "echo", &echoStub{payloadHook: func(payload []byte) {
		if string(payload) == "blocker" {
			started <- struct{}{}
			<-release
			return
		}
		ran.Add(1)
	}})
	client, done := startServerConn(s)
	defer func() { client.Close(); <-done }()

	bg := context.Background()
	expiring, cancel := context.WithTimeout(bg, 30*time.Millisecond)
	defer cancel()
	send := func(b []byte) { require.NoError(t, client.Send(b, 1)) }
	send(requestFrame(t, bg, 1, 1, 1, []byte("blocker")))
	send(requestFrame(t, bg, 2, 1, 1, []byte("blocker")))
	<-started
	<-started
	send(requestFrame(t, bg, 3, 1, 1, []byte("to be cancelled")))
	send(requestFrame(t, expiring, 4, 1, 1, []byte("to expire")))
	send(serializeStreamClose(3, RequestCancelled, ""))
	send(requestFrame(t, bg, 5, 1, 1, nil)) // queue full: its reply shows the frames above were read
	busy := recvResponse(t, client)
	require.Equal(t, uint64(5), busy.requestID)
	<-expiring.Done()
	time.Sleep(30 * time.Millisecond) // the server's timer started a little later
	close(release)

	errs := map[uint64]string{}
	for i := 0; i < 4; i++ {
		r := recvResponse(t, client)
		errs[r.requestID] = r.errMsg
	}
	assert.Equal(t, map[uint64]string{1: "", 2: "", 3: context.Canceled.Error(), 4: context.DeadlineExceeded.Error()}, errs)
	assert.Zero(t, ran.Load(), "an abandoned request reached the handler")
}

// TestCancelFrameOnlyMatchesRequests: a cancellation for a request that is not
// running is ignored, and never touches a stream that has the same id.
func TestCancelFrameOnlyMatchesRequests(t *testing.T) {
	handlerErr := make(chan error, 1)
	svc := &funcStreamService{handler: func(_ int64, stream *ServerStream) error {
		_, err := stream.Recv()
		handlerErr <- err
		return nil
	}}
	var failures atomic.Int32
	s := NewServer(ServerConfig{ErrHandler: func(error) { failures.Add(1) }})
	s.RegisterServer(1, "echo", &echoStub{})
	s.RegisterServer(2, "stream", svc)
	client, done := startServerConn(s)
	defer func() { client.Close(); <-done }()

	require.NoError(t, client.Send(serializeStreamOpen(context.Background(), 7, 2, 1, 0), 2))
	require.NoError(t, client.Send(serializeStreamClose(7, RequestCancelled, ""), 1))
	require.NoError(t, client.Send(serializeStreamClose(99, RequestCancelled, ""), 1))
	require.NoError(t, client.Send(requestFrame(t, context.Background(), 8, 1, 1, []byte("ok")), 1))
	assert.Equal(t, "ok", string(recvResponse(t, client).payload))
	select {
	case err := <-handlerErr:
		t.Fatalf("the stream ended: %v", err)
	case <-time.After(50 * time.Millisecond):
	}
	// An ordinary CLOSE still ends it.
	require.NoError(t, client.Send(serializeStreamClose(7, StreamStatusError, ""), 2))
	assert.Error(t, waitErr(t, handlerErr, "the stream to end"))
	assert.Zero(t, failures.Load())
}

// TestWhatAnAbandonedCallSends: a call that is over before it starts sends
// nothing, a cancelled one tells the server once, and one that ran out of time
// says nothing, as the server was given the deadline. A stuck connection does not
// hold up the caller.
func TestWhatAnAbandonedCallSends(t *testing.T) {
	release := make(chan struct{})
	started := make(chan struct{}, 4)
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", &echoStub{payloadHook: func(payload []byte) {
		if string(payload) == "block" {
			started <- struct{}{}
			<-release
		}
	}})
	c := newPipeClient(t, s)
	defer close(release)
	_, err := echoCall(c, context.Background(), "connect")
	require.NoError(t, err)

	conn := clientConn(t, c)
	frames := make(chan []byte, 16)
	stuck := make(chan struct{})
	conn.sendHook = func(b []byte) error {
		b = append([]byte(nil), b...)
		frames <- b
		r := serialize.NewReader(b)
		var prefix [16]byte
		_ = DeserializePrefix(&prefix, r)
		if prefix == StreamPrefix {
			<-stuck // the peer has stopped reading
		}
		return conn.rawSend(b)
	}

	cancelled, cancel := context.WithCancel(context.Background())
	cancel()
	_, err = echoCall(c, cancelled, "block")
	assert.ErrorIs(t, err, context.Canceled)
	assert.Empty(t, frames, "a call that was already cancelled must not be sent")

	expiring, cancel := context.WithTimeout(context.Background(), 30*time.Millisecond)
	defer cancel()
	_, err = echoCall(c, expiring, "block")
	assert.ErrorIs(t, err, context.DeadlineExceeded)
	time.Sleep(30 * time.Millisecond)
	assert.Len(t, frames, 1, "only the request")
	<-frames

	ctx, cancel := context.WithCancel(context.Background())
	callErr := make(chan error, 1)
	<-started
	go func() {
		_, err := echoCall(c, ctx, "block")
		callErr <- err
	}()
	<-started
	cancel()
	assert.ErrorIs(t, waitErr(t, callErr, "the caller, held up by a stuck connection"), context.Canceled)
	require.Eventually(t, func() bool { return len(frames) == 2 }, 2*time.Second, time.Millisecond)
	<-frames
	r := serialize.NewReader(<-frames)
	var prefix [16]byte
	require.NoError(t, DeserializePrefix(&prefix, r))
	assert.Equal(t, StreamPrefix, prefix)
	var id uint64
	var kind, status uint8
	require.NoError(t, serialize.DeserializeUInt64(&id, r))
	require.NoError(t, serialize.DeserializeUInt8(&kind, r))
	require.NoError(t, serialize.DeserializeUInt8(&status, r))
	assert.Equal(t, uint64(2), id)
	assert.Equal(t, StreamFrameClose, kind)
	assert.Equal(t, RequestCancelled, status)
	close(stuck)
}

// TestRequestAfterCloseIsCancelled: a request read while the connection is being
// closed must not run with a context that never ends.
func TestRequestAfterCloseIsCancelled(t *testing.T) {
	_, serverEnd := memPipe()
	sc := newServerConn(serverEnd, 0)
	sc.close()
	req := &unaryRequest{id: 1, ctx: context.Background()}
	sc.reqMu.Lock()
	sc.trackLocked(req, 0)
	sc.reqMu.Unlock()
	assert.ErrorIs(t, req.ctx.Err(), context.Canceled)
}

// TestStreamDeadlineEndsStreamOnServer: a stream opened with a deadline ends on
// the server at that deadline even if the client never says so.
func TestStreamDeadlineEndsStreamOnServer(t *testing.T) {
	type result struct {
		hasDeadline bool
		recvErr     error
		ctxErr      error
	}
	ended := make(chan result, 1)
	svc := &funcStreamService{handler: func(_ int64, stream *ServerStream) error {
		_, ok := stream.Context().Deadline()
		_, err := stream.Recv()
		ended <- result{ok, err, stream.Context().Err()}
		return nil
	}}
	s := NewServer(ServerConfig{})
	s.RegisterServer(2, "stream", svc)
	client, done := startServerConn(s)
	defer func() { client.Close(); <-done }()

	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	require.NoError(t, client.Send(serializeStreamOpen(ctx, 1, 2, 1, 0), 2))
	select {
	case r := <-ended:
		assert.Equal(t, result{true, context.DeadlineExceeded, context.DeadlineExceeded}, r)
	case <-time.After(3 * time.Second):
		t.Fatal("the stream outlived its deadline")
	}
}
