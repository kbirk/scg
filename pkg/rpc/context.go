package rpc

import (
	"context"
	"encoding/binary"
	"math"
	"time"

	"github.com/kbirk/scg/pkg/serialize"
)

type metadataKey struct{}

type Metadata struct {
	vals map[string][]byte
}

func NewMetadata() *Metadata {
	return &Metadata{
		vals: make(map[string][]byte),
	}
}

func (m *Metadata) Put(key string, value Message) {
	m.vals[key] = value.ToBytes()
}

func (m *Metadata) PutBytes(key string, value []byte) {
	m.vals[key] = value
}

func (m *Metadata) PutString(key string, value string) {
	size := serialize.BitSizeString(value)
	writer := serialize.NewWriter(serialize.BitsToBytes(size))
	serialize.SerializeString(writer, value)
	m.vals[key] = writer.Bytes()
}

func (m *Metadata) Append(other *Metadata) {
	for k, v := range other.vals {
		m.vals[k] = v
	}
}

func (m *Metadata) Get(msg Message, key string) (bool, error) {
	bs, ok := m.vals[key]
	if !ok {
		return false, nil
	}
	return true, msg.FromBytes(bs)
}

func (m *Metadata) GetBytes(key string) ([]byte, bool) {
	val, ok := m.vals[key]
	return val, ok
}

func (m *Metadata) GetString(key string) (string, bool, error) {
	bs, ok := m.vals[key]
	if !ok {
		return "", false, nil
	}

	var val string
	reader := serialize.NewReader(bs)
	err := serialize.DeserializeString(&val, reader)
	if err != nil {
		return "", true, err
	}

	return val, true, nil
}

func NewContextWithMetadata(ctx context.Context, metadata *Metadata) context.Context {
	return context.WithValue(ctx, metadataKey{}, metadata)
}

// AppendMetadataToContext returns a context carrying the union of the
// metadata already on ctx and metadata (entries in metadata win). The existing
// Metadata is never mutated: it may be shared with the parent context and with
// requests in flight on other goroutines. A nil metadata clears the metadata
// on the returned context (as in earlier releases).
func AppendMetadataToContext(ctx context.Context, metadata *Metadata) context.Context {
	if metadata == nil {
		return context.WithValue(ctx, metadataKey{}, metadata)
	}
	existing := GetMetadataFromContext(ctx)
	if existing == nil {
		return context.WithValue(ctx, metadataKey{}, metadata)
	}
	merged := &Metadata{vals: make(map[string][]byte, len(existing.vals)+len(metadata.vals))}
	merged.Append(existing)
	merged.Append(metadata)
	return context.WithValue(ctx, metadataKey{}, merged)
}

func GetMetadataFromContext(ctx context.Context) *Metadata {
	v := ctx.Value(metadataKey{})
	if v != nil {
		md, ok := v.(*Metadata)
		if ok {
			return md
		}
	}
	return nil
}

// Reserved metadata keys carry what the runtimes tell each other about a call.
// They never appear in the Metadata a service sees; a peer that predates them
// treats them as ordinary metadata. Both values are 8 little-endian bytes.
const (
	// timeoutKey is the time left until the context's deadline, in microseconds. A
	// duration is sent rather than a time so the peers' clocks need not agree.
	timeoutKey = "scg-timeout"
	// schemaKey is the fingerprint of the method's messages; see CheckSchema.
	schemaKey = "scg-schema"
)

const reservedSize = 8

func isReserved(key string) bool {
	return key == timeoutKey || key == schemaKey
}

// wireContext is what is sent of a call's context.
type wireContext struct {
	vals        map[string][]byte // entries with reserved keys are not sent
	count       int               // entries sent, reserved ones included
	deadline    time.Time
	hasDeadline bool
	schema      uint64 // 0 = none
}

func newWireContext(ctx context.Context, schema uint64) wireContext {
	w := wireContext{schema: schema}
	if md := GetMetadataFromContext(ctx); md != nil {
		w.vals = md.vals
	}
	for k := range w.vals {
		if !isReserved(k) {
			w.count++
		}
	}
	if w.deadline, w.hasDeadline = ctx.Deadline(); w.hasDeadline {
		w.count++
	}
	if schema != 0 {
		w.count++
	}
	return w
}

func bitSizeEntry(key string, size int) int {
	return serialize.BitSizeString(key) + serialize.BitSizeUInt32(uint32(size)) + size*8
}

func serializeEntry(writer *serialize.Writer, key string, val []byte) {
	serialize.SerializeString(writer, key)
	serialize.SerializeUInt32(writer, uint32(len(val)))
	writer.WriteBytes(val)
}

func serializeReserved(writer *serialize.Writer, key string, val uint64) {
	var buf [reservedSize]byte
	binary.LittleEndian.PutUint64(buf[:], val)
	serializeEntry(writer, key, buf[:])
}

func (w *wireContext) bitSize() int {
	size := serialize.BitSizeUInt32(uint32(w.count))
	if w.hasDeadline {
		size += bitSizeEntry(timeoutKey, reservedSize)
	}
	if w.schema != 0 {
		size += bitSizeEntry(schemaKey, reservedSize)
	}
	for k, v := range w.vals {
		if !isReserved(k) {
			size += bitSizeEntry(k, len(v))
		}
	}
	return size
}

// timeoutMicros returns the time left as it is sent: at least 1, as 0 means that
// there is no limit, and rounded up, as the server's deadline must not be earlier
// than the client's.
func timeoutMicros(left time.Duration) uint64 {
	if left <= 0 {
		return 1
	}
	return uint64((left-1)/time.Microsecond) + 1
}

func (w *wireContext) serialize(writer *serialize.Writer) {
	serialize.SerializeUInt32(writer, uint32(w.count))
	if w.hasDeadline {
		serializeReserved(writer, timeoutKey, timeoutMicros(time.Until(w.deadline)))
	}
	if w.schema != 0 {
		serializeReserved(writer, schemaKey, w.schema)
	}
	for k, v := range w.vals {
		if !isReserved(k) {
			serializeEntry(writer, k, v)
		}
	}
}

// BitSizeContext returns the encoded size of ctx (see SerializeContext).
func BitSizeContext(ctx context.Context) int {
	w := newWireContext(ctx, 0)
	return w.bitSize()
}

// SerializeContext writes ctx's metadata and, if it has a deadline, the time left
// until it.
func SerializeContext(writer *serialize.Writer, ctx context.Context) {
	w := newWireContext(ctx, 0)
	w.serialize(writer)
}

// callInfo is what the client says about a call through reserved metadata.
type callInfo struct {
	timeout time.Duration // time allowed for the call (0 = no limit)
	schema  uint64        // fingerprint of the method's messages (0 = not given)
}

// set records the value of a reserved key. A value that is malformed, or too
// large to represent, counts as not given.
func (c *callInfo) set(key string, val []byte) {
	if len(val) != reservedSize {
		return
	}
	n := binary.LittleEndian.Uint64(val)
	switch key {
	case timeoutKey:
		if n <= uint64(math.MaxInt64/time.Microsecond) {
			c.timeout = time.Duration(n) * time.Microsecond
		}
	case schemaKey:
		c.schema = n
	}
}

type schemaContextKey struct{}

// CheckSchema returns an error if ctx, the context of a call to method that has
// just arrived, says that the client was generated from different definitions of
// the messages the method exchanges. Generated code calls it before it decodes
// any of them; schema is the fingerprint it was generated with.
func CheckSchema(ctx context.Context, method string, schema uint64) error {
	theirs, ok := ctx.Value(schemaContextKey{}).(uint64)
	if !ok || theirs == schema {
		return nil
	}
	return &rejection{
		codedError: codedError{
			msg:      "schema mismatch: the client and the server were generated from different definitions of " + method,
			sentinel: ErrSchemaMismatch,
		},
		code: ErrorCodeSchemaMismatch,
	}
}

// DeserializeContext adds the metadata read from reader to ctx. A deadline sent
// with it is not applied: that takes a cancel function, which only the server has
// a use for.
func DeserializeContext(ctx *context.Context, reader *serialize.Reader) error {
	_, err := deserializeContext(ctx, reader)
	return err
}

// deserializeContext is DeserializeContext that also returns what the client says
// about the call.
func deserializeContext(ctx *context.Context, reader *serialize.Reader) (info callInfo, err error) {
	var size uint32
	if err := serialize.DeserializeUInt32(&size, reader); err != nil {
		return info, err
	}
	if size > 0 {
		// Context is deserialized on every request and, for streaming, on every
		// OPEN *before* auth runs. Bound the declared entry count against the
		// remaining bytes (each entry carries at least a length-prefixed key and
		// a length-prefixed value) so a hostile frame cannot drive a huge loop
		// or allocation pre-auth.
		if err := serialize.CheckLength(reader, size); err != nil {
			return info, err
		}
		var md *Metadata
		for i := 0; i < int(size); i++ {
			var k string
			err = serialize.DeserializeString(&k, reader)
			if err != nil {
				return info, err
			}

			var size uint32
			err := serialize.DeserializeUInt32(&size, reader)
			if err != nil {
				return info, err
			}

			// Bound the declared value length before allocating (raw bytes, one
			// byte each).
			if err := serialize.CheckLength(reader, size); err != nil {
				return info, err
			}
			val := make([]byte, size)
			if err := reader.ReadBytes(val); err != nil {
				return info, err
			}

			if isReserved(k) {
				info.set(k, val)
				continue
			}
			if md == nil {
				md = NewMetadata()
			}
			md.PutBytes(k, val)
		}
		if md != nil {
			*ctx = context.WithValue(*ctx, metadataKey{}, md)
		}
	}
	return info, nil
}
