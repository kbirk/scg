package rpc

import (
	"context"
	"errors"
	"sync/atomic"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	"github.com/kbirk/scg/pkg/serialize"
)

// Peers generated from different definitions of a method's messages are told so
// instead of misreading each other.

const (
	testSchema  = uint64(0x0102030405060708)
	otherSchema = uint64(0x1112131415161718)
)

// checkedStub does what generated code does: it checks the fingerprint before it
// decodes anything. Its unary method is 1 and its stream method 2.
type checkedStub struct {
	echoStub
	handled atomic.Int32
	err     atomic.Pointer[error] // returned by the unary handler if set
}

func (s *checkedStub) HandleWrapper(ctx context.Context, mw []Middleware, requestID uint64, r *serialize.Reader) []byte {
	if err := CheckSchema(ctx, "Echo.Call", testSchema); err != nil {
		return RespondWithError(requestID, err)
	}
	s.handled.Add(1)
	if err := s.err.Load(); err != nil {
		return RespondWithError(requestID, *err)
	}
	return s.echoStub.HandleWrapper(ctx, mw, requestID, r)
}

func (s *checkedStub) HandleStreamWrapper(ctx context.Context, stream *ServerStream, methodID uint64) error {
	if err := CheckSchema(stream.Context(), "Echo.Stream", testSchema); err != nil {
		return err
	}
	s.handled.Add(1)
	return stream.Send(&rawMsg{data: []byte("hello")})
}

func callWithSchema(c *Client, methodID uint64, schema uint64) error {
	_, err := c.CallWithSchema(context.Background(), 1, methodID, schema, &rawMsg{data: []byte("x")})
	return err
}

func streamWithSchema(t *testing.T, c *Client, schema uint64) error {
	t.Helper()
	stream, err := c.OpenStreamWithSchema(context.Background(), 1, 2, schema)
	require.NoError(t, err)
	_, err = stream.Recv()
	return err
}

func TestSchemaEncoding(t *testing.T) {
	assert.Equal(t, "scg-schema", schemaKey)
	assert.Equal(t, uint8(4), ErrorCodeSchemaMismatch)

	md := NewMetadata()
	md.PutString("token", "abc")
	md.PutBytes(schemaKey, []byte("an application's own value"))
	ctx := NewContextWithMetadata(context.Background(), md)

	for _, schema := range []uint64{0, testSchema} {
		wire := newWireContext(ctx, schema)
		w := serialize.NewWriter(serialize.BitsToBytes(wire.bitSize()))
		wire.serialize(w)
		assert.Equal(t, serialize.BitsToBytes(wire.bitSize()), len(w.Bytes()))
		out := context.Background()
		info, err := deserializeContext(&out, serialize.NewReader(w.Bytes()))
		require.NoError(t, err)
		assert.Equal(t, schema, info.schema)
		assert.Len(t, GetMetadataFromContext(out).vals, 1, "reserved keys must not reach the service")
	}

	for _, tc := range []struct {
		name string
		val  []byte
		want uint64
	}{
		{"little endian", []byte{8, 7, 6, 5, 4, 3, 2, 1}, testSchema},
		{"empty", nil, 0},
		{"short", make([]byte, 7), 0},
		{"long", []byte{1, 2, 3, 4, 5, 6, 7, 8, 9}, 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			w := serialize.NewWriter(64)
			serialize.SerializeUInt32(w, 1)
			serializeEntry(w, "scg-schema", tc.val)
			out := context.Background()
			info, err := deserializeContext(&out, serialize.NewReader(w.Bytes()))
			require.NoError(t, err)
			assert.Equal(t, callInfo{schema: tc.want}, info)
			assert.Nil(t, GetMetadataFromContext(out))
		})
	}
}

func TestSchemaMismatchIsRejected(t *testing.T) {
	stub := &checkedStub{}
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", stub)
	c := newPipeClient(t, s)

	err := callWithSchema(c, 1, otherSchema)
	assert.ErrorIs(t, err, ErrSchemaMismatch)
	assert.ErrorContains(t, err, "Echo.Call")
	err = streamWithSchema(t, c, otherSchema)
	assert.ErrorIs(t, err, ErrSchemaMismatch)
	assert.ErrorContains(t, err, "Echo.Stream")
	assert.Zero(t, stub.handled.Load(), "the handler must not run")

	// The connection stays usable, for callers that agree and for those that
	// predate fingerprints.
	assert.NoError(t, callWithSchema(c, 1, testSchema))
	assert.NoError(t, streamWithSchema(t, c, testSchema))
	assert.NoError(t, callWithSchema(c, 1, 0))
	assert.NoError(t, streamWithSchema(t, c, 0))
	_, err = c.Call(context.Background(), 1, 1, &rawMsg{})
	assert.NoError(t, err)
	assert.EqualValues(t, 5, stub.handled.Load())
}

func TestAllowSchemaMismatch(t *testing.T) {
	stub := &checkedStub{}
	s := NewServer(ServerConfig{AllowSchemaMismatch: true})
	s.RegisterServer(1, "echo", stub)
	c := newPipeClient(t, s)
	assert.NoError(t, callWithSchema(c, 1, otherSchema))
	assert.NoError(t, streamWithSchema(t, c, otherSchema))
	assert.EqualValues(t, 2, stub.handled.Load())
}

// TestPassedOnMismatchKeepsNoCode: a handler that returns a mismatch it met as a
// client of another server is not mistaken for a mismatch with this one.
func TestPassedOnMismatchKeepsNoCode(t *testing.T) {
	stub := &checkedStub{}
	received := newRemoteError("schema mismatch: elsewhere", ErrorCodeSchemaMismatch)
	require.ErrorIs(t, received, ErrSchemaMismatch)
	stub.err.Store(&received)
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", stub)
	c := newPipeClient(t, s)
	err := callWithSchema(c, 1, testSchema)
	assert.EqualError(t, err, "schema mismatch: elsewhere")
	assert.NotErrorIs(t, err, ErrSchemaMismatch)
}

// TestClientSendsSchemaUntilAccepted: a method's fingerprint is sent until the
// server has answered a call that carried it, and again on a new connection.
func TestClientSendsSchemaUntilAccepted(t *testing.T) {
	sent := make(chan uint64, 1)
	stub := &checkedStub{}
	s := NewServer(ServerConfig{})
	s.RegisterServer(1, "echo", stub)
	tr := &pipeTransport{server: s}
	c := NewClient(ClientConfig{Transport: &hookedTransport{tr, func(conn *memConn, b []byte) error {
		r := serialize.NewReader(b)
		var prefix [16]byte
		require.NoError(t, DeserializePrefix(&prefix, r))
		if prefix == StreamPrefix {
			var id uint64
			var kind uint8
			require.NoError(t, serialize.DeserializeUInt64(&id, r))
			require.NoError(t, serialize.DeserializeUInt8(&kind, r))
			if kind != StreamFrameOpen {
				return conn.rawSend(b)
			}
		}
		ctx := context.Background()
		info, err := deserializeContext(&ctx, r)
		require.NoError(t, err)
		sent <- info.schema
		return conn.rawSend(b)
	}}})
	defer c.Close()

	call := func(methodID, schema uint64) error { return callWithSchema(c, methodID, schema) }
	assert.ErrorIs(t, call(1, otherSchema), ErrSchemaMismatch)
	assert.Equal(t, otherSchema, <-sent)
	assert.ErrorIs(t, call(1, otherSchema), ErrSchemaMismatch, "a rejected fingerprint must be sent again")
	assert.Equal(t, otherSchema, <-sent)

	failure := errors.New("failed")
	stub.err.Store(&failure)
	assert.EqualError(t, call(1, testSchema), "failed")
	assert.Equal(t, testSchema, <-sent)
	stub.err.Store(nil)

	assert.NoError(t, call(1, testSchema))
	assert.Equal(t, testSchema, <-sent, "an error does not show that the fingerprint was accepted")
	assert.NoError(t, call(1, testSchema))
	assert.Zero(t, <-sent, "an accepted fingerprint need not be sent again")
	assert.NoError(t, call(3, testSchema))
	assert.Equal(t, testSchema, <-sent, "each method has its own")

	for i := 0; i < 2; i++ {
		assert.NoError(t, streamWithSchema(t, c, testSchema))
		assert.Equal(t, testSchema, <-sent, "a stream always carries it")
	}

	// A new connection may lead to another server.
	require.NoError(t, c.Close())
	assert.NoError(t, call(1, testSchema))
	assert.Equal(t, testSchema, <-sent)
	assert.EqualValues(t, 2, tr.dials.Load())

	// An answer from the old connection says nothing about the new one.
	c.mu.Lock()
	gen := c.connGen
	c.mu.Unlock()
	c.markSchemaChecked(&pendingCall{connGen: gen - 1, serviceID: 1, methodID: 9, schema: testSchema})
	assert.NoError(t, call(9, testSchema))
	assert.Equal(t, testSchema, <-sent)
}

// hookedTransport passes every frame the client sends to hook.
type hookedTransport struct {
	*pipeTransport
	hook func(conn *memConn, b []byte) error
}

func (h *hookedTransport) Connect() (Connection, error) {
	c, err := h.pipeTransport.Connect()
	if err != nil {
		return nil, err
	}
	conn := c.(*memConn)
	conn.sendHook = func(b []byte) error { return h.hook(conn, b) }
	return conn, nil
}
