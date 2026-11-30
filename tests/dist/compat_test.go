package disttest

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// Wire compatibility of the v1 star across releases: nodes of an older
// build (gogovm and gogovm_mcu, with images from that build's gogo CLI)
// and of this one in the same star, each side as the server. make
// test-dist-compat builds the old side from COMPAT_REV (default e3c625a6,
// the last commit before the peer runtime) and sets
//
//	GOGO_VM_OLD, GOGO_VM_MCU_OLD  the old gogovm and gogovm_mcu
//	GOGO_CLI_OLD                  the old gogo CLI (its compiler and libraries)

// oldStarter starts nodes on the old VM named by env, with images the old
// CLI builds; skipped when either is unset.
func oldStarter(t *testing.T, env string) starter {
	t.Helper()
	vm, cli := os.Getenv(env), os.Getenv("GOGO_CLI_OLD")
	if vm == "" || cli == "" {
		t.Skipf("%s and GOGO_CLI_OLD are not set: make test-dist-compat", env)
	}
	return func(t *testing.T, prog string, cfg ...string) *node {
		t.Helper()
		image := filepath.Join(t.TempDir(), prog+".ggb")
		if out, err := exec.Command(cli, "build", "-o", image, filepath.Join("progs", prog)).CombinedOutput(); err != nil {
			t.Fatalf("old gogo build %s: %v\n%s", prog, err, out)
		}
		cmd := exec.Command(vm, "--host-net", image)
		cmd.Env = append(os.Environ(), "GOGO_CONFIG="+writeConfig(t, cfg))
		return launch(t, "old "+prog, cmd)
	}
}

// mcuStarter starts nodes on this build's gogovm_mcu (the board
// configuration); skipped when GOGO_VM_MCU is unset.
func mcuStarter(t *testing.T) starter {
	t.Helper()
	if os.Getenv("GOGO_VM_MCU") == "" {
		t.Skip("GOGO_VM_MCU is not set")
	}
	return func(t *testing.T, prog string, cfg ...string) *node {
		t.Helper()
		return startOn(t, "GOGO_VM_MCU", prog, nil, nil, cfg...)
	}
}

func TestCrossVersionStar(t *testing.T) {
	old := oldStarter(t, "GOGO_VM_OLD")
	oldMCU := oldStarter(t, "GOGO_VM_MCU_OLD")
	mcu := mcuStarter(t)
	for _, c := range []struct {
		name          string
		server, board starter
	}{
		{"old server, new boards", old, start},
		{"new server, old boards", start, old},
		{"new server, old MCU boards", start, oldMCU},
		{"old server, new MCU boards", old, mcu},
	} {
		t.Run(strings.ReplaceAll(c.name, " ", "_"), func(t *testing.T) { star(t, c.server, c.board) })
	}
}

func TestCrossVersionServerLost(t *testing.T) {
	old := oldStarter(t, "GOGO_VM_OLD")
	t.Run("old_server", func(t *testing.T) { serverLost(t, old, start) })
	t.Run("new_server", func(t *testing.T) { serverLost(t, start, old) })
}
