package chat

import (
	"context"
	"sync"
	"time"

	"github.com/kbirk/scg/pkg/rpc"
	"github.com/kbirk/scg/test/scg/generated/pingpong"
)

// What a probed call reported, as the Count of the pong.
const (
	ProbePending  int32 = 0 // unknown name, or still running
	ProbeEnded    int32 = 1 // its context ended; it had no deadline
	ProbeDeadline int32 = 2 // its context ended; it had a deadline
	ProbeRanOut   int32 = 3 // its context had not ended after probeLimit
)

const probeLimit = 5 * time.Second

// probeLinger delays the reply to a call that has ended, which could otherwise
// arrive before the caller's own timer fires.
const probeLinger = 100 * time.Millisecond

var probes sync.Map // name -> outcome

// ProbeMiddleware lets a client see, from another process, what the end of one of
// its calls looks like to the handler. A ping with "probe" metadata runs until
// its context ends and records how that went under the given name; a ping with
// "probe-result" metadata returns what was recorded under that name.
func ProbeMiddleware(ctx context.Context, req rpc.Message, next rpc.Handler) (rpc.Message, error) {
	md := rpc.GetMetadataFromContext(ctx)
	if md == nil {
		return next(ctx, req)
	}
	if name, ok, _ := md.GetString("probe"); ok {
		outcome := ProbeEnded
		if _, limited := ctx.Deadline(); limited {
			outcome = ProbeDeadline
		}
		select {
		case <-ctx.Done():
		case <-time.After(probeLimit):
			outcome = ProbeRanOut
		}
		probes.Store(name, outcome)
		time.Sleep(probeLinger)
		return &pingpong.PongResponse{}, nil
	}
	if name, ok, _ := md.GetString("probe-result"); ok {
		outcome, _ := probes.LoadOrStore(name, ProbePending)
		return &pingpong.PongResponse{Pong: pingpong.Pong{Count: outcome.(int32)}}, nil
	}
	return next(ctx, req)
}
