package disttest

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

const mailboxEx = "../../examples/mailbox"

// startMailbox runs examples/mailbox with its /flash in root and the
// arguments args (KEY=VALUE), logging (log=1) and with no screen to draw.
func startMailbox(t *testing.T, root string, args ...string) *node {
	t.Helper()
	return startArgs(t, mailboxEx, []string{"--screen", "none", "--fs-root", root}, append(args, "log=1"))
}

// TestMailbox runs examples/mailbox as three nodes: a mail to a node
// online is delivered and acked, one to a node not there yet waits in the
// outbox until it joins, the history survives a restart (and a compaction
// to fewer mails), and a mail queued while the hub is down goes out when
// the hub is back.
func TestMailbox(t *testing.T) {
	port := freePort(t)
	hub := fmt.Sprintf("hub=127.0.0.1:%d", port)
	ra, rb, rc := t.TempDir(), t.TempDir(), t.TempDir()

	alice := startMailbox(t, ra, "name=alice", "port="+strconv.Itoa(port))
	alice.waitLine(fmt.Sprintf("mailbox: hub on port %d", port))
	bob := startMailbox(t, rb, "name=bob", hub, "send=alice:hello", "send=carol:hi")
	bob.waitLine("queued bob#1 -> alice: hello")
	bob.waitLine("delivered bob#1 -> alice")
	alice.waitLine("got bob#1 -> alice: hello")
	bob.waitLine("pending bob#2 -> carol: not found")

	// carol joins: her pending mail goes out at once (node.Up).
	carol := startMailbox(t, rc, "name=carol", hub)
	carol.waitLine("got bob#2 -> carol: hi")
	bob.waitLine("delivered bob#2 -> carol")

	// The history survives a restart; keep=1 compacts it to one mail.
	bob.kill()
	bob = startMailbox(t, rb, "name=bob", hub)
	bob.waitLine("mailbox: bob loaded 2 mails (0 pending)")
	bob.waitLine("mailbox: joined 127.0.0.1:" + strconv.Itoa(port))
	bob.kill()
	bob = startMailbox(t, rb, "name=bob", hub, "keep=1")
	bob.waitLine("mailbox: bob loaded 1 mails (0 pending)")
	bob.kill()

	// The hub goes; a mail queued meanwhile goes out when it is back. Its
	// id continues from before the compaction.
	alice.kill()
	bob = startMailbox(t, rb, "name=bob", hub, "send=alice:again")
	bob.waitLine("queued bob#3 -> alice: again")
	bob.waitLine("mailbox: connect: connection refused")
	alice = startMailbox(t, ra, "name=alice", "port="+strconv.Itoa(port))
	alice.waitLine("mailbox: alice loaded 1 mails (0 pending)")
	alice.waitLine("got bob#3 -> alice: again")
	bob.waitLine("delivered bob#3 -> alice")
	carol.waitLine("mailbox: hub lost")
	if _, err := os.Stat(filepath.Join(rb, "flash", "mailbox.log")); err != nil {
		t.Errorf("history file: %v", err)
	}
}

// TestMailboxKeys drives the UI of examples/mailbox: on a keyboard board
// (the host's simulated keys) a typed mail, and on a StickS3 (gogovm
// --board sticks3: the two buttons, gpio 11 and 12) a canned one.
func TestMailboxKeys(t *testing.T) {
	port := freePort(t)
	hub := fmt.Sprintf("hub=127.0.0.1:%d", port)
	alice := startMailbox(t, t.TempDir(), "name=alice", "port="+strconv.Itoa(port))
	alice.waitLine(fmt.Sprintf("mailbox: hub on port %d", port))

	// Type "hi" and Enter; the recipient is alice, the only one known.
	kb := startMailboxInput(t, nil, "key h\nkey i\nkey enter\n", "name=kb", hub, "peers=alice")
	kb.waitLine("queued kb#1 -> alice: hi")
	alice.waitLine("got kb#1 -> alice: hi")
	kb.waitLine("delivered kb#1 -> alice")
	kb.waitSub("|> ")
	kb.waitSub("alice    hi")

	// A (new mail), B (the second text), A (pick it), A (send to alice).
	stick := startMailboxInput(t, []string{"--board", "sticks3"}, "11 0\n11 1\n12 0\n12 1\n11 0\n11 1\n11 0\n11 1\n",
		"name=stick", hub, "peers=alice")
	alice.waitLine("got stick#1 -> alice: On my way")
	stick.waitLine("delivered stick#1 -> alice")
	stick.waitSub("to alice, delivered")
}

// startMailboxInput runs examples/mailbox with a screen (the text dump:
// stdout is no terminal) and input as its stdin (keys and buttons).
func startMailboxInput(t *testing.T, flags []string, input string, args ...string) *node {
	t.Helper()
	vm := os.Getenv("GOGO_VM")
	if vm == "" {
		t.Fatal("GOGO_VM is not set: run `make test-go`, or build the VM with `make vm` and set GOGO_VM=$PWD/build/gogovm")
	}
	argv := append(append([]string{"--host-net"}, flags...), "--fs-root", t.TempDir(), build(t, mailboxEx))
	cmd := exec.Command(vm, append(append(argv, args...), "log=1")...)
	cmd.Env = append(os.Environ(), "GOGO_CONFIG="+writeConfig(t, nil))
	cmd.Stdin = strings.NewReader(input)
	return launch(t, "mailbox", cmd)
}

// waitSub waits until a line the node printed contains sub.
func (n *node) waitSub(sub string) {
	n.t.Helper()
	deadline := time.After(15 * time.Second)
	for {
		for _, l := range n.output() {
			if strings.Contains(l, sub) {
				return
			}
		}
		select {
		case <-n.more:
		case <-n.done:
			n.t.Fatalf("%s exited (%v) without printing %q", n.name, n.err, sub)
		case <-deadline:
			n.t.Fatalf("%s: no line with %q within 15 s", n.name, sub)
		}
	}
}
