package test

import (
	"context"
	"errors"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/kbirk/scg/pkg/rpc"
	"github.com/kbirk/scg/pkg/rpc/tcp"
	"github.com/kbirk/scg/pkg/rpc/websocket"
	"github.com/kbirk/scg/test/go/chat"
	"github.com/kbirk/scg/test/scg/generated/pingpong"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

// TestResponseExceedsServerSendLimit: a response the server cannot send (over
// its MaxSendMessageSize) is replaced by an error response rather than leaving
// the caller waiting forever.
func TestResponseExceedsServerSendLimit(t *testing.T) {
	cases := []struct {
		name   string
		port   int
		server func(port int) rpc.ServerTransport
		client func(port int) rpc.ClientTransport
	}{
		{"tcp", 18850,
			func(p int) rpc.ServerTransport {
				return tcp.NewServerTransport(tcp.ServerTransportConfig{Port: p, MaxSendMessageSize: 512})
			},
			func(p int) rpc.ClientTransport {
				return tcp.NewClientTransport(tcp.ClientTransportConfig{Host: "127.0.0.1", Port: p})
			}},
		{"ws", 18851,
			func(p int) rpc.ServerTransport {
				return websocket.NewServerTransport(websocket.ServerTransportConfig{Port: p, MaxSendMessageSize: 512})
			},
			func(p int) rpc.ClientTransport {
				return websocket.NewClientTransport(websocket.ClientTransportConfig{Host: "127.0.0.1", Port: p})
			}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			server := rpc.NewServer(rpc.ServerConfig{Transport: tc.server(tc.port), ErrHandler: func(error) {}})
			pingpong.RegisterPingPongServer(server, &pingpongServer{})
			go server.ListenAndServe()
			waitForPort(t, tc.port)
			defer server.Shutdown(context.Background())

			client := rpc.NewClient(rpc.ClientConfig{Transport: tc.client(tc.port)})
			defer client.Close()
			pp := pingpong.NewPingPongClient(client)

			ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			defer cancel()
			// The echoed payload makes the response exceed the 512-byte limit.
			big := pingpong.PingRequest{Ping: pingpong.Ping{Payload: pingpong.TestPayload{ValString: string(make([]byte, 4096))}}}
			_, err := pp.Ping(ctx, &big)
			require.Error(t, err)
			assert.NotErrorIs(t, err, context.DeadlineExceeded, "the caller must get an error response, not a hang")
			assert.Contains(t, err.Error(), "exceeds send limit")

			// Small responses still work on the same connection.
			_, err = pp.Ping(ctx, &pingpong.PingRequest{})
			require.NoError(t, err)
		})
	}
}

// TestConcurrentCallsAcrossReconnect hammers one client from many goroutines
// while its connection is repeatedly closed, exercising the dial singleflight,
// generation-guarded teardown and request registry under -race. Every call
// must either succeed or fail promptly; none may hang.
func TestConcurrentCallsAcrossReconnect(t *testing.T) {
	const port = 18852
	server := rpc.NewServer(rpc.ServerConfig{Transport: tcp.NewServerTransport(tcp.ServerTransportConfig{Port: port})})
	pingpong.RegisterPingPongServer(server, &pingpongServer{})
	go server.ListenAndServe()
	waitForPort(t, port)
	defer server.Shutdown(context.Background())

	client := rpc.NewClient(rpc.ClientConfig{
		Transport:  tcp.NewClientTransport(tcp.ClientTransportConfig{Host: "127.0.0.1", Port: port}),
		ErrHandler: func(error) {},
	})
	defer client.Close()
	pp := pingpong.NewPingPongClient(client)

	stop := make(chan struct{})
	var wg sync.WaitGroup
	var ok, failed atomic.Int64
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; ; i++ {
				select {
				case <-stop:
					return
				default:
				}
				ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
				resp, err := pp.Ping(ctx, &pingpong.PingRequest{Ping: pingpong.Ping{Count: int32(i)}})
				cancel()
				if err != nil {
					if errors.Is(err, context.DeadlineExceeded) {
						t.Errorf("call hung until its deadline: %v", err)
						return
					}
					failed.Add(1)
					continue
				}
				if resp.Pong.Count != int32(i)+1 {
					t.Errorf("goroutine %d: got count %d want %d", g, resp.Pong.Count, i+1)
					return
				}
				ok.Add(1)
			}
		}(g)
	}
	for i := 0; i < 20; i++ {
		time.Sleep(15 * time.Millisecond)
		client.Close()
	}
	close(stop)
	wg.Wait()
	t.Logf("ok=%d failed(during close)=%d", ok.Load(), failed.Load())
	assert.Greater(t, ok.Load(), int64(100))
}

// faultyService misbehaves in the ways a handler can take down a server: it
// panics, or returns neither a response nor an error.
type faultyService struct {
	pingpongServer
	chat.ChatServer
}

func (s *faultyService) Ping(ctx context.Context, req *pingpong.PingRequest) (*pingpong.PongResponse, error) {
	switch req.Ping.Count {
	case -1:
		panic("ping exploded")
	case -2:
		return nil, nil
	}
	return s.pingpongServer.Ping(ctx, req)
}

func (s *faultyService) Connect(*pingpong.Chat_ConnectStreamServer) error {
	panic("connect exploded")
}

func (s *faultyService) Upload(*pingpong.Chat_UploadStreamServer) (*pingpong.UploadSummary, error) {
	return nil, nil
}

// TestFaultyHandlersAreContained: through generated code and a real transport,
// a handler that panics or returns nil, nil fails its own call only.
func TestFaultyHandlersAreContained(t *testing.T) {
	const port = 18853
	var reports atomic.Int64
	server := rpc.NewServer(rpc.ServerConfig{
		Transport:  tcp.NewServerTransport(tcp.ServerTransportConfig{Port: port}),
		ErrHandler: func(error) { reports.Add(1) },
	})
	pingpong.RegisterPingPongServer(server, &faultyService{})
	pingpong.RegisterChatServer(server, &faultyService{})
	go server.ListenAndServe()
	waitForPort(t, port)
	defer server.Shutdown(context.Background())

	client := rpc.NewClient(rpc.ClientConfig{
		Transport: tcp.NewClientTransport(tcp.ClientTransportConfig{Host: "127.0.0.1", Port: port}),
	})
	defer client.Close()
	pp := pingpong.NewPingPongClient(client)
	cc := pingpong.NewChatClient(client)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	for _, count := range []int32{-1, -2} {
		_, err := pp.Ping(ctx, &pingpong.PingRequest{Ping: pingpong.Ping{Count: count}})
		require.ErrorContains(t, err, "internal server error")
	}

	stream, err := cc.Connect(ctx)
	require.NoError(t, err)
	_, err = stream.Recv()
	require.ErrorContains(t, err, "internal server error")

	upload, err := cc.Upload(ctx)
	require.NoError(t, err)
	_, err = upload.CloseAndRecv()
	require.ErrorContains(t, err, "internal server error")

	// The same connection still works, and every fault was reported.
	resp, err := pp.Ping(ctx, &pingpong.PingRequest{Ping: pingpong.Ping{Count: 1}})
	require.NoError(t, err)
	assert.Equal(t, int32(2), resp.Pong.Count)
	assert.Equal(t, int64(4), reports.Load())
}

// watchedChat's Connect handler only waits for its stream to end, as a push-only
// handler does between messages, and reports when it does.
type watchedChat struct {
	chat.ChatServer
	started chan struct{}
	ended   chan struct{}
}

func (s *watchedChat) Connect(stream *pingpong.Chat_ConnectStreamServer) error {
	s.started <- struct{}{}
	<-stream.Context().Done()
	s.ended <- struct{}{}
	return nil
}

// TestClientErrorsAndCancellation covers, over real transports, what a client
// can tell about a failed call and how far a failure or cancellation reaches.
func TestClientErrorsAndCancellation(t *testing.T) {
	const clientSendLimit = 4096
	cases := []struct {
		name   string
		port   int
		server func(port int) rpc.ServerTransport
		client func(port int) rpc.ClientTransport
	}{
		{"tcp", 18854,
			func(p int) rpc.ServerTransport {
				return tcp.NewServerTransport(tcp.ServerTransportConfig{Port: p})
			},
			func(p int) rpc.ClientTransport {
				return tcp.NewClientTransport(tcp.ClientTransportConfig{Host: "127.0.0.1", Port: p, MaxSendMessageSize: clientSendLimit})
			}},
		{"ws", 18855,
			func(p int) rpc.ServerTransport {
				return websocket.NewServerTransport(websocket.ServerTransportConfig{Port: p})
			},
			func(p int) rpc.ClientTransport {
				return websocket.NewClientTransport(websocket.ClientTransportConfig{Host: "127.0.0.1", Port: p, MaxSendMessageSize: clientSendLimit})
			}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			watched := &watchedChat{started: make(chan struct{}, 1), ended: make(chan struct{}, 1)}
			server := rpc.NewServer(rpc.ServerConfig{Transport: tc.server(tc.port), MaxConcurrentRequests: 1})
			pingpong.RegisterPingPongServer(server, &pingpongServer{})
			pingpong.RegisterChatServer(server, watched)
			go server.ListenAndServe()
			waitForPort(t, tc.port)
			defer server.Shutdown(context.Background())

			client := rpc.NewClient(rpc.ClientConfig{Transport: tc.client(tc.port)})
			defer client.Close()
			pp := pingpong.NewPingPongClient(client)
			cc := pingpong.NewChatClient(client)
			_, err := pp.Ping(context.Background(), &pingpong.PingRequest{})
			require.NoError(t, err)

			// Cancelling a stream ends its handler without the client calling Recv.
			ctx, cancel := context.WithCancel(context.Background())
			defer cancel()
			stream, err := cc.Connect(ctx)
			require.NoError(t, err)
			<-watched.started
			cancel()
			select {
			case <-watched.ended:
			case <-time.After(3 * time.Second):
				t.Fatal("the handler was not told that the client cancelled")
			}
			_, err = stream.Recv()
			assert.ErrorIs(t, err, context.Canceled)

			// One call runs and one waits; the rest are turned away as busy, and an
			// oversized stream open in the meantime affects none of them.
			results := make(chan error, 6)
			for i := 0; i < cap(results); i++ {
				go func() {
					_, err := pp.Ping(sleepCtx(300), &pingpong.PingRequest{})
					results <- err
				}()
			}
			time.Sleep(100 * time.Millisecond)
			md := rpc.NewMetadata()
			md.PutBytes("big", make([]byte, 2*clientSendLimit))
			_, err = cc.Connect(rpc.NewContextWithMetadata(context.Background(), md))
			assert.ErrorIs(t, err, rpc.ErrMessageTooLarge)
			busy := 0
			for i := 0; i < cap(results); i++ {
				if err := <-results; err != nil {
					assert.ErrorIs(t, err, rpc.ErrServerBusy)
					busy++
				}
			}
			assert.Equal(t, cap(results)-2, busy)

			// A call in flight when the connection closes says so.
			inFlight := make(chan error, 1)
			go func() {
				_, err := pp.Ping(sleepCtx(300), &pingpong.PingRequest{})
				inFlight <- err
			}()
			time.Sleep(100 * time.Millisecond)
			client.Close()
			assert.ErrorIs(t, <-inFlight, rpc.ErrConnectionClosed)
		})
	}
}
