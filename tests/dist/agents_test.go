package disttest

import (
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"strings"
	"sync"
	"testing"
	"time"
)

const agentsEx = "../../examples/agents"

// testKey is the API key the tests give examples/agents: it must never
// show in its output, and never reach a plain http server.
const testKey = "sk-test-SECRET-0123456789abcdef"

// fakeLLM is an OpenAI-compatible chat completions server for
// examples/agents: reply makes each answer from the agent's role (taken
// from its system prompt), the number of user messages it sent (its
// history plus the new one) and the whole request text. It records how
// many requests were in flight at once and the Authorization headers.
type fakeLLM struct {
	url      string
	mu       sync.Mutex
	inFlight int
	maxIn    int
	calls    map[string]int
	auth     []string
	reply    func(role string, users int, text string, call int) (status int, body string)
}

type chatReq struct {
	Model     string `json:"model"`
	MaxTokens int    `json:"max_tokens"`
	Messages  []struct {
		Role    string `json:"role"`
		Content string `json:"content"`
	} `json:"messages"`
}

func startFakeLLM(t *testing.T, reply func(role string, users int, text string, call int) (int, string)) *fakeLLM {
	t.Helper()
	f := &fakeLLM{calls: map[string]int{}, reply: reply}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	f.url = "http://" + ln.Addr().String() + "/v1"
	srv := &http.Server{Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method != "POST" || r.URL.Path != "/v1/chat/completions" || r.Header.Get("Content-Type") != "application/json" {
			http.Error(w, "bad request line", 400)
			return
		}
		body, _ := io.ReadAll(r.Body)
		var req chatReq
		if err := json.Unmarshal(body, &req); err != nil || len(req.Messages) < 2 || req.Messages[0].Role != "system" || req.Model != "fake-model" || req.MaxTokens <= 0 {
			http.Error(w, fmt.Sprintf("bad request body %q", body), 400)
			return
		}
		role := strings.Fields(req.Messages[0].Content + " - - - -")[3] // "You are the <role> ..."
		users := 0
		for _, m := range req.Messages {
			if m.Role == "user" {
				users++
			}
		}
		f.mu.Lock()
		f.inFlight++
		if f.inFlight > f.maxIn {
			f.maxIn = f.inFlight
		}
		f.calls[role]++
		call := f.calls[role]
		f.auth = append(f.auth, r.Header.Get("Authorization"))
		f.mu.Unlock()
		defer func() {
			f.mu.Lock()
			f.inFlight--
			f.mu.Unlock()
		}()
		status, out := f.reply(role, users, string(body), call)
		if status == 0 { // hang until the client gives up
			select {
			case <-r.Context().Done():
			case <-time.After(20 * time.Second):
			}
			return
		}
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(status)
		io.WriteString(w, out)
	})}
	go srv.Serve(ln)
	t.Cleanup(func() { srv.Close() })
	return f
}

// completion is a chat completion response with content text.
func completion(text string) string {
	b, _ := json.Marshal(map[string]any{
		"id": "chatcmpl-fake", "object": "chat.completion",
		"choices": []any{map[string]any{"index": 0, "message": map[string]any{"role": "assistant", "content": text}, "finish_reason": "stop"}},
		"usage":   map[string]any{"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
	})
	return string(b)
}

// teamReply is a well-behaved team: the researcher's draft and the
// skeptic's objection carry the count of user messages the agent sent
// (so a second round shows it kept its history), and each answer takes
// 300 ms (so overlapping calls show). The editor asks for a revision of
// draft 1 and accepts draft 2, or whatever it has when the rounds are
// over.
func teamReply(role string, users int, text string, call int) (int, string) {
	time.Sleep(300 * time.Millisecond)
	switch role {
	case "researcher":
		return 200, completion(fmt.Sprintf("draft %d", users))
	case "skeptic":
		return 200, completion(fmt.Sprintf("objection %d", users))
	case "editor":
		if strings.Contains(text, "The rounds are over") {
			return 200, completion("FINAL: best effort")
		}
		if strings.Contains(text, "draft 2") {
			return 200, completion("FINAL: the answer, from draft 2")
		}
		return 200, completion("REVISE: say more")
	}
	return 500, `{"error":{"message":"unknown role"}}`
}

// agentVariants runs f with the host's limits and, under --board
// cardputer, a board's (16 KB actors by default, a 160 KB arena).
func agentVariants(t *testing.T, f func(t *testing.T, flags []string)) {
	t.Run("host", func(t *testing.T) { f(t, []string{"--screen", "none"}) })
	t.Run("cardputer", func(t *testing.T) { f(t, []string{"--board", "cardputer", "--screen", "none"}) })
}

// runAgents runs examples/agents against base with args and waits for it
// to end; the key is given as an argument (on a board it is a config key).
// The key must not show in its output or diagnostics.
func runAgents(t *testing.T, flags []string, base string, args ...string) *node {
	t.Helper()
	a := append([]string{"base=" + base, "model=fake-model", "key=" + testKey, "task=Name three primes."}, args...)
	n := startArgs(t, agentsEx, flags, a)
	n.wait()
	out := strings.Join(n.output(), "\n") + "\n" + n.errs
	for i := 0; i+8 <= len(testKey); i++ { // not even a part of it
		if strings.Contains(out, testKey[i:i+8]) {
			t.Errorf("a part of the key (%q) shows in the output:\n%s", testKey[i:i+8], out)
			break
		}
	}
	return n
}

func (n *node) has(line string) {
	n.t.Helper()
	for _, l := range n.output() {
		if l == line {
			return
		}
	}
	n.t.Errorf("no line %q in:\n%s", line, strings.Join(n.output(), "\n"))
}

func (n *node) hasNot(sub string) {
	n.t.Helper()
	for _, l := range n.output() {
		if strings.Contains(l, sub) {
			n.t.Errorf("unexpected line %q", l)
		}
	}
}

// TestAgents: two rounds of researcher and skeptic (at once) and the
// editor, who accepts the second draft. Each agent remembers its own
// conversation (draft 2 comes from two user messages), the key is not sent
// over plain http, and six calls of 10 tokens are counted.
func TestAgents(t *testing.T) {
	agentVariants(t, func(t *testing.T, flags []string) {
		f := startFakeLLM(t, teamReply)
		n := runAgents(t, flags, f.url)
		want := []string{
			"agents> the key is not sent over http:// (https only)",
			"task> Name three primes.",
			"agents> round 1 of 2",
			"researcher> draft 1",
			"skeptic> objection 1",
			"editor> REVISE: say more",
			"agents> round 2 of 2",
			"researcher> draft 2",
			"skeptic> objection 2",
			"editor> FINAL: the answer, from draft 2",
			"final> the answer, from draft 2",
			"agents> done: 6 calls, 60 tokens",
		}
		if got := strings.Join(n.output(), "\n"); got != strings.Join(want, "\n") {
			t.Errorf("output\n--- got ---\n%s\n--- want ---\n%s", got, strings.Join(want, "\n"))
		}
		f.mu.Lock()
		defer f.mu.Unlock()
		if f.maxIn < 2 {
			t.Errorf("at most %d calls in flight at once, want the researcher's and the skeptic's together", f.maxIn)
		}
		for _, a := range f.auth {
			if a != "" {
				t.Errorf("Authorization %q sent over http", a)
			}
		}
	})
}

// TestAgentsAPIError: a 401 whose message quotes the key (as some APIs
// do) stops the run with the status and the message, the key redacted.
func TestAgentsAPIError(t *testing.T) {
	agentVariants(t, func(t *testing.T, flags []string) {
		f := startFakeLLM(t, func(role string, users int, text string, call int) (int, string) {
			return 401, `{"error":{"message":"Incorrect API key provided: ` + testKey + `.","type":"invalid_request_error"}}`
		})
		n := runAgents(t, flags, f.url)
		msg := "HTTP 401: Incorrect API key provided: [redacted]."
		n.has("researcher> (no reply: " + msg + ")")
		n.has("skeptic> (no reply: " + msg + ")")
		n.has("agents> stopping: researcher: " + msg)
		n.has("agents> done: 2 calls, 0 tokens")
		n.hasNot("editor>")

		// A body that is not JSON is not shown, only its size: here the
		// key straddles the 120th byte, where a cut would split it.
		plain := strings.Repeat("x", 100) + " bad key " + testKey
		f = startFakeLLM(t, func(role string, users int, text string, call int) (int, string) {
			return 401, plain
		})
		n = runAgents(t, flags, f.url)
		n.has(fmt.Sprintf("agents> stopping: researcher: HTTP 401: (a body of %d bytes)", len(plain)))

		// A long JSON message is redacted first, then cut to 160 bytes;
		// the start of a key (not the whole of it) left at the cut goes too.
		long := strings.Repeat("y", 155) + testKey[:12] + "zzz"
		f = startFakeLLM(t, func(role string, users int, text string, call int) (int, string) {
			return 401, `{"error":{"message":"` + long + `"}}`
		})
		n = runAgents(t, flags, f.url)
		n.has("agents> stopping: researcher: HTTP 401: " + strings.Repeat("y", 155) + "...")

		// Any key is redacted, however short.
		f = startFakeLLM(t, func(role string, users int, text string, call int) (int, string) {
			return 429, `{"error":"slow down, k3y"}`
		})
		n = runAgents(t, flags, f.url, "key=k3y")
		n.has("agents> stopping: researcher: HTTP 429: slow down, [redacted]")
	})
}

// TestAgentsTimeout: the skeptic's API calls hang. Each is reported as
// timed out after agents.timeout, and the others carry on: the run ends
// with the researcher's second draft accepted.
func TestAgentsTimeout(t *testing.T) {
	agentVariants(t, func(t *testing.T, flags []string) {
		f := startFakeLLM(t, func(role string, users int, text string, call int) (int, string) {
			if role == "skeptic" {
				return 0, ""
			}
			return teamReply(role, users, text, call)
		})
		n := runAgents(t, flags, f.url, "timeout=1000")
		n.has("skeptic> (no reply: timed out after 1000 ms)")
		n.has("researcher> draft 2")
		n.has("final> the answer, from draft 2")
		n.has("agents> done: 6 calls, 40 tokens")
	})
}

// TestAgentsCrash: the researcher's first reply breaks the API's contract
// (200 without choices): the agent crashes (actor.Fail(BadFormat), reason
// 90), the coordinator restarts it and asks again; the run goes on.
func TestAgentsCrash(t *testing.T) {
	agentVariants(t, func(t *testing.T, flags []string) {
		f := startFakeLLM(t, func(role string, users int, text string, call int) (int, string) {
			if role == "researcher" && call == 1 {
				return 200, `{"unexpected": true}`
			}
			return teamReply(role, users, text, call)
		})
		n := runAgents(t, flags, f.url, "rounds=1")
		n.has("agents> researcher crashed (reason 90), restarted 1/3")
		n.has("researcher> draft 1") // asked again after the restart
		n.has("editor> REVISE: say more")
		n.hasNot("round 2")
		n.has("final> best effort")
	})
}

// TestAgentsBounds: an editor who never accepts gets agents.rounds rounds
// and then one request for the final answer; a token budget smaller than
// the work stops the run early.
func TestAgentsBounds(t *testing.T) {
	never := func(role string, users int, text string, call int) (int, string) {
		if role == "editor" {
			if strings.Contains(text, "The rounds are over") {
				return 200, completion("FINAL: best effort")
			}
			return 200, completion("REVISE: again")
		}
		return teamReply(role, users, text, call)
	}
	agentVariants(t, func(t *testing.T, flags []string) {
		f := startFakeLLM(t, never)
		n := runAgents(t, flags, f.url, "rounds=3")
		n.has("agents> round 3 of 3")
		n.hasNot("round 4")
		n.has("final> best effort")
		n.has("agents> done: 10 calls, 100 tokens")

		f = startFakeLLM(t, never)
		n = runAgents(t, flags, f.url, "rounds=3", "budget=50")
		n.has("agents> token budget spent (50 of 50)")
		n.hasNot("round 3")
		n.hasNot("final> best effort") // no more calls once the budget is spent
		n.has("final> draft 2")
	})
}

// TestAgentsKeys: on a Cardputer (the simulated keyboard, a screen) with
// no task configured, the task is typed; the settings come from the
// config store, as on a board. The run's transcript is drawn on the screen
// (and printed: agents.log=1).
func TestAgentsKeys(t *testing.T) {
	vm := os.Getenv("GOGO_VM")
	if vm == "" {
		t.Fatal("GOGO_VM is not set: run `make test-go`, or build the VM with `make vm` and set GOGO_VM=$PWD/build/gogovm")
	}
	f := startFakeLLM(t, teamReply)
	conf := writeConfig(t, []string{"agents.base=" + f.url, "agents.model=fake-model", "agents.key=" + testKey,
		"agents.rounds=1", "agents.log=1"})
	cmd := exec.Command(vm, "--host-net", "--board", "cardputer", "--fs-root", t.TempDir(), build(t, agentsEx))
	cmd.Env = append(os.Environ(), "GOGO_CONFIG="+conf)
	cmd.Stdin = strings.NewReader("key h\nkey i\nkey enter\n")
	n := launch(t, "agents", cmd)
	n.waitLine("task> hi")
	n.waitLine("final> best effort")
	n.waitLine("agents> done: 4 calls, 40 tokens")
	n.waitSub("Enter: new task")
	if out := strings.Join(n.output(), "\n"); strings.Contains(out, testKey) {
		t.Errorf("the key shows in the output")
	}
}

// TestAgentsCoordinatorCrash: the coordinator crashes (agents.crash=1, a
// test setting) in round 1. Its agents and its gate are linked to it and
// end with it: 200 ms later none of them is still running (each would
// leak on every crash and rerun otherwise; the ui checks with
// actor.Limit). On a Cardputer with the keyboard the ui then waits for a
// new task; a run with arguments ends.
func TestAgentsCoordinatorCrash(t *testing.T) {
	agentVariants(t, func(t *testing.T, flags []string) {
		f := startFakeLLM(t, teamReply)
		n := runAgents(t, flags, f.url, "crash=1")
		n.has("researcher> draft 1")
		n.has("agents> the coordinator crashed (reason 10)")
		n.has("agents> the crashed run left 0 actors running")
		n.hasNot("editor>")
	})

	vm := os.Getenv("GOGO_VM")
	if vm == "" {
		t.Fatal("GOGO_VM is not set: run `make test-go`, or build the VM with `make vm` and set GOGO_VM=$PWD/build/gogovm")
	}
	f := startFakeLLM(t, teamReply)
	conf := writeConfig(t, []string{"agents.base=" + f.url, "agents.model=fake-model", "agents.rounds=1",
		"agents.log=1", "agents.crash=1"})
	cmd := exec.Command(vm, "--host-net", "--board", "cardputer", "--fs-root", t.TempDir(), build(t, agentsEx))
	cmd.Env = append(os.Environ(), "GOGO_CONFIG="+conf)
	cmd.Stdin = strings.NewReader("key a\nkey enter\n")
	n := launch(t, "agents", cmd)
	n.waitLine("agents> the coordinator crashed (reason 10)")
	n.waitLine("agents> the crashed run left 0 actors running")
	n.waitSub("Enter: new task")
}
