package rpc

import "github.com/kbirk/scg/pkg/serialize"

var (
	RequestPrefix = [16]byte{
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x73, 0x63, 0x67,
		0x2D, 0x72, 0x65, 0x71,
		0x75, 0x65, 0x73, 0x74}
	ResponsePrefix = [16]byte{
		0x00, 0x00, 0x00, 0x00,
		0x73, 0x63, 0x67, 0x2D,
		0x72, 0x65, 0x73, 0x70,
		0x6F, 0x6E, 0x73, 0x65}
	// StreamPrefix tags every streaming frame (OPEN/MSG/HALF_CLOSE/CLOSE). It is
	// distinct from the unary prefixes so the unary fast path is unchanged and a
	// streaming-capable peer interoperates with it. "scg-stream"
	StreamPrefix = [16]byte{
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x73, 0x63,
		0x67, 0x2D, 0x73, 0x74,
		0x72, 0x65, 0x61, 0x6D}
)

const (
	ErrorResponse   = uint8(0x01)
	MessageResponse = uint8(0x02)
)

// DefaultMaxRecvMessageSize is the per-frame receive cap applied by transports
// when none is configured (MaxRecvMessageSize == 0). It bounds the buffer a
// peer can force the receiver to allocate from a single length-prefixed frame,
// closing the pre-auth "tiny frame declares a 4 GiB body" allocation DoS while
// leaving ample headroom for legitimate messages. Deployments that need larger
// frames set MaxRecvMessageSize explicitly.
const DefaultMaxRecvMessageSize uint32 = 32 << 20 // 32 MiB

// Streaming frame kinds. Carried as a uint8 immediately after the stream id.
const (
	StreamFrameOpen      = uint8(0x01) // client -> server: open a stream (ctx, serviceID, methodID)
	StreamFrameMessage   = uint8(0x02) // bidirectional: a single serialized message
	StreamFrameHalfClose = uint8(0x03) // sender is done sending, still receiving
	StreamFrameClose     = uint8(0x04) // terminal: status + message
	StreamFramePing      = uint8(0x05) // connection-level keepalive probe (stream id ignored)
	StreamFramePong      = uint8(0x06) // connection-level keepalive reply (stream id ignored)
)

// Stream close statuses, carried in a CLOSE frame.
const (
	StreamStatusOK    = uint8(0x00)
	StreamStatusError = uint8(0x01)
)

// Error codes identify rejections made by the server itself, so the client can
// return the matching sentinel error. A unary error response carries its code in
// one byte after the message; a stream CLOSE carries it as the status. Peers that
// predate the codes ignore the extra byte and treat any status other than OK as
// an error, and a response without a code is a plain error. An error returned by
// a handler never carries a code: these mean the request did not run.
const (
	ErrorCodeServerShuttingDown = uint8(0x02) // ErrServerShuttingDown
	ErrorCodeServerBusy         = uint8(0x03) // ErrServerBusy
	ErrorCodeSchemaMismatch     = uint8(0x04) // ErrSchemaMismatch
)

// RequestCancelled is the status of a CLOSE frame that names a unary request
// instead of a stream, telling the server that the caller no longer wants the
// answer. Requests and streams take their ids from one sequence, and servers that
// predate it ignore a CLOSE for a stream they don't know.
const RequestCancelled = uint8(0x05)

type Message interface {
	BitSize() int
	ToJSON() ([]byte, error)
	FromJSON([]byte) error
	ToBytes() []byte
	FromBytes([]byte) error
	Serialize(*serialize.Writer)
	Deserialize(*serialize.Reader) error
}

func BitSizePrefix() int {
	return 16 * 8
}

func SerializePrefix(writer *serialize.Writer, data [16]byte) {
	writer.WriteBytes(data[:])
}

func DeserializePrefix(data *[16]byte, reader *serialize.Reader) error {
	return reader.ReadBytes(data[:])
}
