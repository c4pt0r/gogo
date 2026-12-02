package main

import (
	"bytes"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"gogotools/compiler"
)

// writeImg writes a minimal image that requires names.
func writeImg(t *testing.T, dir, name string, names ...string) string {
	t.Helper()
	b := compiler.NewImageBuilder()
	f := b.AddFunc("main", 0, 1)
	b.SetFuncCode(f, []uint32{uint32(compiler.OpRet)})
	b.SetEntry(f)
	b.AddExport("main", f)
	b.SetRequires(names)
	img, err := b.Bytes()
	if err != nil {
		t.Fatal(err)
	}
	p := filepath.Join(dir, name)
	if err := os.WriteFile(p, img, 0o644); err != nil {
		t.Fatal(err)
	}
	return p
}

func fwRun(t *testing.T, args ...string) (string, string, error) {
	t.Helper()
	var out bytes.Buffer
	err := firmwareCmd(args, &out, func(string, ...string) error {
		t.Fatal("must not run idf.py")
		return nil
	})
	b, _ := os.ReadFile(filepath.Join(argOut(args), "sdkconfig.gogo"))
	return out.String(), string(b), err
}

func argOut(args []string) string {
	for i, a := range args {
		if a == "-o" {
			return args[i+1]
		}
	}
	return ""
}

func TestFirmwareUnion(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb", "tcp")
	b := writeImg(t, d, "b.ggb", "power")
	_, cfg, err := fwRun(t, "-board", "sticks3", "-o", d, a, b)
	if err != nil {
		t.Fatal(err)
	}
	want := "CONFIG_GOGO_NET=y\nCONFIG_GOGO_KBD=n\nCONFIG_GOGO_BATTERY=y\nCONFIG_GOGO_SD=n\nCONFIG_GOGO_FS_EXFAT=n\nCONFIG_GOGO_FONT_CJK=y\nCONFIG_GOGO_IMU=y\nCONFIG_GOGO_IR=y\nCONFIG_GOGO_AUDIO=y\nCONFIG_GOGO_TLS=y\nCONFIG_GOGO_SCREEN=y\nCONFIG_GOGO_DIST=y\nCONFIG_GOGO_FLOAT=n\nCONFIG_GOGO_BLE=y\nCONFIG_GOGO_BLE_PROV=y\nCONFIG_GOGO_PROV_DRYRUN=n\nCONFIG_GOGO_PROV_TEST_ENTER=n\nCONFIG_GOGO_IO_HELPER=n\nCONFIG_GOGO_FLASH_ASYNC=n\nCONFIG_GOGO_BOARD_PORTS=n\n"
	if !strings.HasSuffix(cfg, want) {
		t.Fatalf("overlay:\n%s", cfg)
	}
}

func TestFirmwareCardputerDefaults(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	out, cfg, err := fwRun(t, "-board", "cardputer", "-o", d, a)
	if err != nil {
		t.Fatal(err)
	}
	want := "CONFIG_GOGO_NET=n\nCONFIG_GOGO_KBD=n\nCONFIG_GOGO_BATTERY=n\nCONFIG_GOGO_SD=y\nCONFIG_GOGO_FS_EXFAT=y\nCONFIG_GOGO_FONT_CJK=y\nCONFIG_GOGO_IMU=y\nCONFIG_GOGO_IR=y\nCONFIG_GOGO_AUDIO=y\nCONFIG_GOGO_TLS=n\nCONFIG_GOGO_SCREEN=y\nCONFIG_GOGO_DIST=n\nCONFIG_GOGO_FLOAT=n\nCONFIG_GOGO_BLE=y\nCONFIG_GOGO_BLE_PROV=n\nCONFIG_GOGO_PROV_DRYRUN=n\nCONFIG_GOGO_PROV_TEST_ENTER=n\nCONFIG_GOGO_IO_HELPER=n\nCONFIG_GOGO_FLASH_ASYNC=n\nCONFIG_GOGO_BOARD_PORTS=n\n"
	if !strings.HasSuffix(cfg, want) {
		t.Fatalf("overlay:\n%s", cfg)
	}
	wantCmd := "idf.py -C platform/esp32s3 -B " + d + " -DGOGO_BOARD=cardputer -DSDKCONFIG=" + d +
		"/sdkconfig -DSDKCONFIG_DEFAULTS=\"sdkconfig.defaults;sdkconfig.ble;sdkconfig.cardputer;sdkconfig.tls-off;" + d + "/sdkconfig.gogo\" -DEXTRA_COMPONENT_DIRS= build"
	if !strings.Contains(out, wantCmd+"\n") {
		t.Fatalf("command missing:\n%s\nwant %s", out, wantCmd)
	}
}

// Every firmware has gpio and /flash; a name no feature provides (a
// host port's, say) cannot be built.
func TestFirmwareBaseAndUnknownNames(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb", "gpio", "/flash")
	_, cfg, err := fwRun(t, "-board", "sticks3", "-o", d, a)
	if err != nil || !strings.Contains(cfg, "CONFIG_GOGO_NET=n\nCONFIG_GOGO_KBD=n\nCONFIG_GOGO_BATTERY=n\n") {
		t.Fatalf("%v\n%s", err, cfg)
	}
	u := writeImg(t, d, "u.ggb", "ui")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, u); err == nil || !strings.Contains(err.Error(), `"ui"`) {
		t.Fatalf("%v", err)
	}
}

func TestFirmwareWithWithout(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	_, cfg, err := fwRun(t, "-board", "cardputer", "-o", d, "-with", "net,kbd", "-without", "cjk,exfat", a)
	if err != nil {
		t.Fatal(err)
	}
	want := "CONFIG_GOGO_NET=y\nCONFIG_GOGO_KBD=y\nCONFIG_GOGO_BATTERY=n\nCONFIG_GOGO_SD=y\nCONFIG_GOGO_FS_EXFAT=n\nCONFIG_GOGO_FONT_CJK=n\nCONFIG_GOGO_IMU=y\nCONFIG_GOGO_IR=y\nCONFIG_GOGO_AUDIO=y\nCONFIG_GOGO_TLS=y\nCONFIG_GOGO_SCREEN=y\nCONFIG_GOGO_DIST=y\nCONFIG_GOGO_FLOAT=n\nCONFIG_GOGO_BLE=y\nCONFIG_GOGO_BLE_PROV=y\nCONFIG_GOGO_PROV_DRYRUN=n\nCONFIG_GOGO_PROV_TEST_ENTER=n\nCONFIG_GOGO_IO_HELPER=n\nCONFIG_GOGO_FLASH_ASYNC=n\nCONFIG_GOGO_BOARD_PORTS=n\n"
	if !strings.HasSuffix(cfg, want) {
		t.Fatalf("overlay:\n%s", cfg)
	}
	// without sd drops exfat too (Kconfig dependency)
	_, cfg, err = fwRun(t, "-board", "cardputer", "-o", d, "-without", "sd", a)
	if err != nil || !strings.Contains(cfg, "CONFIG_GOGO_SD=n\nCONFIG_GOGO_FS_EXFAT=n\n") {
		t.Fatalf("%v\n%s", err, cfg)
	}
	// the same name in -with and -without conflicts
	if _, _, err = fwRun(t, "-board", "cardputer", "-o", d, "-with", "net", "-without", "net", a); err == nil {
		t.Fatal("with and without of the same name should conflict")
	}
}

func TestFirmwareRequiredRemoved(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb", "udp", "/sd")
	for _, f := range []string{"net", "sd"} {
		_, _, err := fwRun(t, "-board", "cardputer", "-o", d, "-without", f, a)
		if err == nil || !strings.Contains(err.Error(), f) || !strings.Contains(err.Error(), "required") {
			t.Fatalf("-without %s: %v", f, err)
		}
	}
}

func TestFirmwareBoardLacks(t *testing.T) {
	d := t.TempDir()
	for _, c := range []struct {
		req  string
		name string
	}{{"kbd", "kbd"}, {"/sd", "sd"}} {
		a := writeImg(t, d, "a.ggb", c.req)
		_, _, err := fwRun(t, "-board", "sticks3", "-o", d, a)
		if err == nil || !strings.Contains(err.Error(), c.name) || !strings.Contains(err.Error(), "sticks3") {
			t.Fatalf("%s: %v", c.name, err)
		}
	}
	a := writeImg(t, d, "a.ggb")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-with", "kbd", a); err == nil || !strings.Contains(err.Error(), "kbd") {
		t.Fatalf("-with kbd: %v", err)
	}
}

func TestFirmwareBadInput(t *testing.T) {
	d := t.TempDir()
	junk := filepath.Join(d, "junk.ggb")
	os.WriteFile(junk, []byte("this is not an image at all, no"), 0o644)
	v9 := filepath.Join(d, "v9.ggb")
	img, _ := os.ReadFile(writeImg(t, d, "ok.ggb"))
	img[4] = byte(compiler.ImageMinor + 1)
	os.WriteFile(v9, img, 0o644)
	for _, p := range []string{junk, v9, filepath.Join(d, "missing.ggb")} {
		_, _, err := fwRun(t, "-board", "sticks3", "-o", d, p)
		if err == nil || !strings.Contains(err.Error(), filepath.Base(p)) {
			t.Fatalf("%s: %v", p, err)
		}
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, junk); !strings.Contains(err.Error(), "not a gogo image") {
		t.Fatal(err)
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, v9); !strings.Contains(err.Error(), "image format "+compiler.VersionString(compiler.ImageMajor<<16|(compiler.ImageMinor+1))) {
		t.Fatal(err)
	}
}

func TestFirmwareArgs(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	for _, args := range [][]string{
		{"-o", d, a},                                      // no board
		{"-board", "x", "-o", d, a},                       // unknown board
		{"-board", "sticks3", "-o", d},                    // no files
		{"-board", "sticks3", "-o", d, "-with", "foo", a}, // unknown feature
	} {
		if _, _, err := fwRun(t, args...); err == nil {
			t.Fatalf("%v: want error", args)
		}
	}
}

func TestFirmwareBuildRuns(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	var got []string
	var out bytes.Buffer
	err := firmwareCmd([]string{"-board", "sticks3", "-o", d, "-build", a}, &out, func(name string, args ...string) error {
		got = append([]string{name}, args...)
		return nil
	})
	if err != nil || len(got) == 0 || got[0] != "idf.py" || got[len(got)-1] != "build" {
		t.Fatalf("%v %v", err, got)
	}
	if got[1] != "-C" || got[2] != "platform/esp32s3" {
		t.Fatalf("%v", got)
	}
}

func TestFirmwareQuotesSpaces(t *testing.T) {
	d := filepath.Join(t.TempDir(), "my build")
	a := writeImg(t, t.TempDir(), "a.ggb")
	out, _, err := fwRun(t, "-board", "cardputer", "-o", d, a)
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{`-B "` + d + `"`, `-DSDKCONFIG="` + d + `/sdkconfig"`,
		`-DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ble;sdkconfig.cardputer;sdkconfig.tls-off;` + d + `/sdkconfig.gogo"`} {
		if !strings.Contains(out, want) {
			t.Fatalf("missing %s in\n%s", want, out)
		}
	}
}

func TestFirmwareStaleSdkconfigRemoved(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	sc := filepath.Join(d, "sdkconfig")
	os.WriteFile(sc, []byte("CONFIG_FOO=1\nCONFIG_GOGO_NET=y\n# CONFIG_GOGO_KBD is not set\n"), 0o644)
	out, _, err := fwRun(t, "-board", "sticks3", "-o", d, a) // net off by default
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(sc); err == nil {
		t.Fatal("stale sdkconfig kept")
	}
	if !strings.Contains(out, "removed") || !strings.Contains(out, "CONFIG_GOGO_NET") {
		t.Fatalf("no notice:\n%s", out)
	}
}

// A reused build directory whose sdkconfig has a test switch on (the
// provisioning dry run) is rebuilt: the overlay always writes them as n.
func TestFirmwareTestSwitchesNeverKept(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	sc := filepath.Join(d, "sdkconfig")
	os.WriteFile(sc, []byte("CONFIG_GOGO_NET=n\n# CONFIG_GOGO_KBD is not set\nCONFIG_GOGO_PROV_DRYRUN=y\n"), 0o644)
	out, cfg, err := fwRun(t, "-board", "sticks3", "-o", d, a)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(sc); err == nil || !strings.Contains(out, "CONFIG_GOGO_PROV_DRYRUN") {
		t.Fatalf("sdkconfig with the dry run kept:\n%s", out)
	}
	if !strings.Contains(cfg, "CONFIG_GOGO_PROV_DRYRUN=n\nCONFIG_GOGO_PROV_TEST_ENTER=n\n") {
		t.Fatalf("overlay:\n%s", cfg)
	}
}

func TestFirmwareMatchingSdkconfigKept(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	sc := filepath.Join(d, "sdkconfig")
	os.WriteFile(sc, []byte("CONFIG_GOGO_NET=n\n# CONFIG_GOGO_KBD is not set\nCONFIG_GOGO_SD=n\n"), 0o644)
	out, _, err := fwRun(t, "-board", "sticks3", "-o", d, a)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(sc); err != nil {
		t.Fatal("matching sdkconfig removed")
	}
	if strings.Contains(out, "removed") {
		t.Fatalf("unexpected notice:\n%s", out)
	}
}

func TestFirmwareLoneDash(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, a, "-"); err == nil {
		t.Fatal("no error for lone -")
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-", a); err == nil {
		t.Fatal("no error for leading -")
	}
}

func TestFirmwareWithExfatWithoutSd(t *testing.T) {
	d := t.TempDir()
	a := writeImg(t, d, "a.ggb")
	if _, _, err := fwRun(t, "-board", "cardputer", "-o", d, "-with", "exfat", "-without", "sd", a); err == nil || !strings.Contains(err.Error(), "exfat") {
		t.Fatalf("%v", err)
	}
}

func TestImageRequiresTruncated(t *testing.T) {
	d := t.TempDir()
	img, _ := os.ReadFile(writeImg(t, d, "a.ggb", "tcp", "/sd"))
	if names, err := compiler.ImageRequires(img); err != nil || strings.Join(names, " ") != "tcp /sd" {
		t.Fatalf("%v %v", names, err)
	}
	for n := 0; n < len(img); n += 4 {
		if _, err := compiler.ImageRequires(img[:n]); err == nil && n < len(img)-12 {
			// only the full image (or one missing just the exports: count and one pair) may parse
			t.Fatalf("%d of %d bytes parsed", n, len(img))
		}
	}
	huge := append([]byte(nil), img...)
	for i := 8; i < 24; i++ {
		huge[i] = 0xff
	}
	if _, err := compiler.ImageRequires(huge); err == nil {
		t.Fatal("huge counts parsed")
	}
}

// The Go board table must match board.h and Kconfig.projbuild.
func TestFirmwareTableMatchesSources(t *testing.T) {
	wd, _ := os.Getwd()
	repo, ok := findRepo(wd) // absolute: findRepo walks up with filepath.Dir
	if !ok {
		t.Skip("not in the repository")
	}
	main := filepath.Join(repo, "platform/esp32s3/main")
	kc, err := os.ReadFile(filepath.Join(main, "Kconfig.projbuild"))
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range fwFeatures {
		for _, frag := range []string{f.offDefaults, f.onDefaults} {
			if frag == "" {
				continue
			}
			if _, err := os.Stat(filepath.Join(repo, "platform/esp32s3", frag)); err != nil {
				t.Errorf("%s: %v", f.name, err)
			}
		}
		if !regexp.MustCompile(`(?m)^\s*config ` + strings.TrimPrefix(f.kconf, "CONFIG_") + `\s*$`).Match(kc) {
			t.Errorf("Kconfig has no %s", f.kconf)
		}
		// the feature's own config block: its depends-on line names each need
		block := regexp.MustCompile(`(?ms)^\s*config ` + strings.TrimPrefix(f.kconf, "CONFIG_") + `\s*$(.*?)^\s*(?:config|menu|endmenu)\b`).FindSubmatch(kc)
		for _, n := range f.needs {
			dep, _ := fwLookup(n)
			re := regexp.MustCompile(`(?m)^\s*depends on .*\b` + strings.TrimPrefix(dep.kconf, "CONFIG_") + `\b`)
			if block == nil || !re.Match(block[1]) {
				t.Errorf("Kconfig: %s should depend on %s", f.kconf, dep.kconf)
			}
		}
	}
	// every Kconfig switch must be reachable through gogo firmware
	for _, m := range regexp.MustCompile(`(?m)^\s*config (GOGO_\w+)\s*$`).FindAllSubmatch(kc, -1) {
		found := false
		for _, f := range fwFeatures {
			found = found || f.kconf == "CONFIG_"+string(m[1])
		}
		found = found || "CONFIG_"+string(m[1]) == fwBoardPortsKconf || "CONFIG_"+string(m[1]) == fwBoardPortNamesKconf // -component
		for _, k := range fwTestKconf {
			found = found || k == "CONFIG_"+string(m[1])
		}
		if !found {
			t.Errorf("Kconfig %s is not in fwFeatures", m[1])
		}
	}
	bh, err := os.ReadFile(filepath.Join(main, "board.h"))
	if err != nil {
		t.Fatal(err)
	}
	board := ""
	seen := map[string]bool{}
	for _, line := range strings.Split(string(bh), "\n") {
		fl := strings.Fields(line)
		if len(fl) >= 3 && fl[0] == "#define" {
			if fl[1] == "BOARD_NAME" {
				board = strings.Trim(fl[2], `"`)
				continue
			}
			for _, f := range fwFeatures {
				if f.hasH == fl[1] && board != "" {
					seen[board+f.name] = true
					if want := fl[2] == "1"; fwBoards[board].has[f.name] != want {
						t.Errorf("board %s feature %s: table %v, board.h %s", board, f.name, fwBoards[board].has[f.name], line)
					}
				}
			}
		}
	}
	for b := range fwBoards {
		for _, f := range fwFeatures {
			if f.hasH != "" && !seen[b+f.name] {
				t.Errorf("board.h has no %s for %s", f.hasH, b)
			}
		}
	}
}

func TestFirmwareImuIr(t *testing.T) {
	d := t.TempDir()
	rx := writeImg(t, d, "rx.ggb", "ir_rx")
	tx := writeImg(t, d, "tx.ggb", "ir_tx")
	im := writeImg(t, d, "im.ggb", "imu")
	// the Cardputer has no receiver
	if _, _, err := fwRun(t, "-board", "cardputer", "-o", d, rx); err == nil || !strings.Contains(err.Error(), "irrx") {
		t.Errorf("cardputer irrx: %v", err)
	}
	if _, cfg, err := fwRun(t, "-board", "cardputer", "-o", d, tx); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_IR=y\n") {
		t.Errorf("cardputer irtx: %v\n%s", err, cfg)
	}
	// irtx and irrx share one switch: removing one that the images do not
	// need is still refused while the other is required
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-without", "irtx", rx); err == nil || !strings.Contains(err.Error(), "irtx") {
		t.Errorf("sticks3 -without irtx with an irrx image: %v", err)
	}
	// nothing requires them: both go together
	if _, cfg, err := fwRun(t, "-board", "sticks3", "-o", d, "-without", "irtx", im); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_IR=n\n") || !strings.Contains(cfg, "CONFIG_GOGO_IMU=y\n") {
		t.Errorf("sticks3 -without irtx: %v\n%s", err, cfg)
	}
	if _, cfg, err := fwRun(t, "-board", "sticks3", "-o", d, "-without", "imu", tx); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_IMU=n\n") || !strings.Contains(cfg, "CONFIG_GOGO_IR=y\n") {
		t.Errorf("sticks3 -without imu: %v\n%s", err, cfg)
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-without", "imu", im); err == nil {
		t.Error("removing a required imu should fail")
	}
}

func TestFirmwareTLS(t *testing.T) {
	d := t.TempDir()
	tls := writeImg(t, d, "tls.ggb", "tcp", "tls")
	none := writeImg(t, d, "none.ggb")
	for _, board := range []string{"sticks3", "cardputer"} {
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, tls); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_NET=y\n") || !strings.Contains(cfg, "CONFIG_GOGO_TLS=y\nCONFIG_GOGO_SCREEN=y\n") {
			t.Errorf("%s: %v\n%s", board, err, cfg)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-without", "tls", tls); err == nil {
			t.Errorf("%s: removing a required tls should fail", board)
		}
		// default on, but only on top of net (Kconfig depends on GOGO_NET)
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, none); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_NET=n\n") || !strings.Contains(cfg, "CONFIG_GOGO_TLS=n\nCONFIG_GOGO_SCREEN=y\n") {
			t.Errorf("%s no net: %v\n%s", board, err, cfg)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, "-with", "net", none); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_TLS=y\nCONFIG_GOGO_SCREEN=y\n") {
			t.Errorf("%s -with net: %v\n%s", board, err, cfg)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, "-with", "net", "-without", "tls", none); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_TLS=n\nCONFIG_GOGO_SCREEN=y\n") {
			t.Errorf("%s -without tls: %v\n%s", board, err, cfg)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-with", "tls", none); err == nil {
			t.Errorf("%s: -with tls without net should fail", board)
		}
		// tls off adds its fragment (mbedTLS back to IDF's defaults); on does not
		if out, _, err := fwRun(t, "-board", board, "-o", d, tls); err != nil || strings.Contains(out, "sdkconfig.tls-off") {
			t.Errorf("%s tls on: %v\n%s", board, err, out)
		}
		if out, _, err := fwRun(t, "-board", board, "-o", d, "-with", "net", "-without", "tls", none); err != nil ||
			!strings.Contains(out, ";sdkconfig.tls-off;") {
			t.Errorf("%s tls off: %v\n%s", board, err, out)
		}
	}
}

// bleprov (Wi-Fi provisioning over BLE) is on with ble whenever net is,
// needs both, and brings no fragment of its own (sdkconfig.ble has its
// lines).
func TestFirmwareBleProv(t *testing.T) {
	d := t.TempDir()
	none := writeImg(t, d, "none.ggb")
	for _, board := range []string{"sticks3", "cardputer"} {
		out, cfg, err := fwRun(t, "-board", board, "-o", d, "-with", "net", none)
		if err != nil || !strings.Contains(cfg, "CONFIG_GOGO_BLE=y\nCONFIG_GOGO_BLE_PROV=y\n") || strings.Count(out, "sdkconfig.ble;") != 1 {
			t.Errorf("%s default: %v\n%s\n%s", board, err, out, cfg)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, none); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_BLE_PROV=n\n") {
			t.Errorf("%s without net: %v\n%s", board, err, cfg)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, "-with", "net", "-without", "bleprov", none); err != nil ||
			!strings.Contains(cfg, "CONFIG_GOGO_BLE=y\nCONFIG_GOGO_BLE_PROV=n\n") {
			t.Errorf("%s -without bleprov: %v\n%s", board, err, cfg)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, "-with", "net", "-without", "ble", none); err != nil ||
			!strings.Contains(cfg, "CONFIG_GOGO_BLE=n\nCONFIG_GOGO_BLE_PROV=n\n") {
			t.Errorf("%s -without ble: %v\n%s", board, err, cfg)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-with", "bleprov", none); err == nil {
			t.Errorf("%s: -with bleprov without net should fail", board)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-with", "net,bleprov", "-without", "ble", none); err == nil {
			t.Errorf("%s: -with bleprov without ble should fail", board)
		}
	}
}

func TestFirmwareAudio(t *testing.T) {
	d := t.TempDir()
	mic := writeImg(t, d, "mic.ggb", "mic")
	spk := writeImg(t, d, "speaker.ggb", "speaker")
	im := writeImg(t, d, "im.ggb", "imu")
	for _, board := range []string{"sticks3", "cardputer"} {
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, mic); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_AUDIO=y\nCONFIG_GOGO_TLS=n\nCONFIG_GOGO_SCREEN=y\n") {
			t.Errorf("%s mic: %v\n%s", board, err, cfg)
		}
		// mic and speaker share one switch: an image that needs one keeps both
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-without", "speaker", mic); err == nil || !strings.Contains(err.Error(), "GOGO_AUDIO") {
			t.Errorf("%s -without speaker with a mic image: %v", board, err)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, "-without", "mic", im); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_AUDIO=n\n") {
			t.Errorf("%s -without mic: %v\n%s", board, err, cfg)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-without", "mic", spk); err == nil {
			t.Errorf("%s: removing a required switch should fail", board)
		}
	}
	if _, err := fwPlan("sticks3", nil, []string{"mic"}, []string{"speaker"}); err == nil || !strings.Contains(err.Error(), "GOGO_AUDIO") {
		t.Errorf("-with mic -without speaker: %v", err)
	}
	on, err := fwPlan("sticks3", nil, nil, []string{"speaker"})
	if err != nil || on["mic"] || on["speaker"] {
		t.Errorf("-without speaker alone: %v %v", on, err)
	}
}

func TestFirmwarePlanSharedIRSwitch(t *testing.T) {
	// an irrx image: -without irtx must name the shared switch
	_, err := fwPlan("sticks3", []string{"ir_rx"}, nil, []string{"irtx"})
	if err == nil || !strings.Contains(err.Error(), "GOGO_IR") || !strings.Contains(err.Error(), "irrx") {
		t.Errorf("-without irtx with an irrx image: %v", err)
	}
	// -with irrx -without irtx contradicts itself through the shared switch
	_, err = fwPlan("sticks3", nil, []string{"irrx"}, []string{"irtx"})
	if err == nil || !strings.Contains(err.Error(), "GOGO_IR") {
		t.Errorf("-with irrx -without irtx: %v", err)
	}
	// -without irtx alone is still fine: both go off
	on, err := fwPlan("sticks3", nil, nil, []string{"irtx"})
	if err != nil || on["irtx"] || on["irrx"] {
		t.Errorf("-without irtx alone: %v %v", on, err)
	}
}

// An image that uses floats requires "float": the firmware gets
// GOGO_FLOAT, which cannot then be removed; without such an image it is
// off unless asked for.
func TestFirmwareFloat(t *testing.T) {
	d := t.TempDir()
	f := writeImg(t, d, "f.ggb", "float")
	plain := writeImg(t, d, "p.ggb")
	for _, board := range []string{"sticks3", "cardputer"} {
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, f); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_FLOAT=y\n") {
			t.Errorf("%s: %v\n%s", board, err, cfg)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-without", "float", f); err == nil || !strings.Contains(err.Error(), "cannot remove float") {
			t.Errorf("%s: -without float of a float image: %v", board, err)
		}
		if _, cfg, err := fwRun(t, "-board", board, "-o", d, "-with", "float", plain); err != nil || !strings.Contains(cfg, "CONFIG_GOGO_FLOAT=y\n") {
			t.Errorf("%s: -with float: %v\n%s", board, err, cfg)
		}
	}
}

// -component builds driver components into the firmware: their
// gogo-driver.json ports satisfy the images' requirements, the board-port
// layer is switched on, and idf.py gets them as EXTRA_COMPONENT_DIRS.
func TestFirmwareComponent(t *testing.T) {
	d := t.TempDir()
	img := writeImg(t, d, "dice.ggb", "acme.dice", "gpio")
	comp := filepath.Join(d, "dice")
	if err := os.MkdirAll(comp, 0o755); err != nil {
		t.Fatal(err)
	}
	write := func(name, text string) {
		if err := os.WriteFile(filepath.Join(comp, name), []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, img); err == nil || !strings.Contains(err.Error(), `"acme.dice", which no gogo firmware provides`) {
		t.Fatalf("without the component: %v", err)
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, img); err == nil || !strings.Contains(err.Error(), "no CMakeLists.txt") {
		t.Errorf("no CMakeLists.txt: %v", err)
	}
	write("CMakeLists.txt", "idf_component_register(SRCS dice.c)\n")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, img); err == nil || !strings.Contains(err.Error(), "no gogo-driver.json") {
		t.Errorf("no gogo-driver.json: %v", err)
	}
	for _, bad := range []string{`{"format": 1, "ports": []}`, `{"format": 1, "ports": ["tcp"]}`, `{"format": 1, "ports": ["gpio"]}`, `{"format": 1, "ports": [""]}`, `not json`,
		`{"format": 1, "ports": ["dice"]}`, `{"format": 1, "ports": ["/sd2"]}`, `{"format": 1, "ports": ["/acme.sd"]}`, `{"format": 1, "ports": ["acme.a,b"]}`, `{"format": 1, "ports": ["acme.a b"]}`,
		`{"format": 1, "ports": ["acme.\u00fc"]}`, `{"format": 1, "ports": [".dice"]}`, `{"format": 1, "ports": ["acme."]}`, `{"format": 1, "ports": ["acme..dice"]}`,
		`{"format": 1, "ports": ["acme.abcdefghijklmnopqrstuvwxyz0"]}`,
		`{"format": 1, "ports": ["a.1", "a.2", "a.3", "a.4", "a.5", "a.6", "a.7", "a.8", "a.9"]}`,
		`{"ports": ["acme.dice"]}`, `{"format": 2, "ports": ["acme.dice"]}`, `{"format": 1, "ports": ["acme.dice"], "future": 1}`,
		`{"format": 1, "Ports": ["acme.dice"]}`} {
		write("gogo-driver.json", bad)
		if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, img); err == nil {
			t.Errorf("gogo-driver.json %s accepted", bad)
		}
	}
	for bad, want := range map[string]string{
		`{"format": 1, "ports": ["a.b"], "ports": ["c.d"]}`: `key "ports" given twice`,
		`{"format": 1, "format": 1, "ports": ["a.b"]}`:      `key "format" given twice`,
		`{"format": 1, "ports": ["a.b", "a.b"]}`:            `lists port "a.b" twice`,
		`{"format": 1, "ports": ["a.b"]} {}`:                `data after the JSON object`,
		`["a.b"]`:                                           `not a JSON object`,
	} {
		write("gogo-driver.json", bad)
		if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, img); err == nil || !strings.Contains(err.Error(), want) {
			t.Errorf("gogo-driver.json %s: %v, want %q", bad, err, want)
		}
	}
	// A UTF-8 byte order mark (some editors write one) is skipped.
	write("gogo-driver.json", "\ufeff"+`{"format": 1, "ports": ["acme.dice"]}`)
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, img); err != nil {
		t.Errorf("with a BOM: %v", err)
	}
	write("gogo-driver.json", `{"format": 1, "ports": ["acme.dice"]}`)
	out, cfg, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, img)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasSuffix(cfg, "CONFIG_GOGO_BOARD_PORTS=y\nCONFIG_GOGO_BOARD_PORT_NAMES=\"acme.dice\"\n") {
		t.Errorf("overlay:\n%s", cfg)
	}
	if !strings.Contains(out, "board ports: acme.dice\n") || !strings.Contains(out, "-DEXTRA_COMPONENT_DIRS="+comp+" build") {
		t.Errorf("output:\n%s", out)
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", comp, "-component", comp, img); err == nil || !strings.Contains(err.Error(), "have one name") {
		t.Errorf("the same component twice: %v", err)
	}
	// The same directory again without it: the switch goes off, and the
	// sdkconfig that had it on is dropped.
	if err := os.WriteFile(filepath.Join(d, "sdkconfig"), []byte(cfg), 0o644); err != nil {
		t.Fatal(err)
	}
	plain := writeImg(t, d, "plain.ggb")
	out, cfg, err = fwRun(t, "-board", "sticks3", "-o", d, plain)
	if err != nil || !strings.HasSuffix(cfg, "CONFIG_GOGO_PROV_DRYRUN=n\nCONFIG_GOGO_PROV_TEST_ENTER=n\nCONFIG_GOGO_IO_HELPER=n\nCONFIG_GOGO_FLASH_ASYNC=n\nCONFIG_GOGO_BOARD_PORTS=n\n") || !strings.Contains(out, "removed") {
		t.Errorf("without -component: %v\n%s\n%s", err, out, cfg)
	}
}

// After a -build with components, the linker map must show each one's
// GOGO_BOARD_PORT entry: a component not linked whole has none.
func TestFirmwareCheckMap(t *testing.T) {
	comps := []fwComponent{{dir: "/x/dice"}, {dir: "/y/acme_led"}}
	both := `
 *(.gogo_board_port)
 .gogo_board_port
                0x3c040150        0x4 esp-idf/main/libmain.a(board_ports.c.obj)
 .gogo_board_port
                0x3c040154        0x4 esp-idf/dice/libdice.a(dice_port.c.obj)
 .gogo_board_port 0x3c040158      0x4 esp-idf/acme_led/libacme_led.a(led_port.c.obj)
`
	if err := fwCheckMap(both, comps); err != nil {
		t.Error(err)
	}
	one := strings.Replace(both, "libacme_led.a", "libother.a", 1)
	if err := fwCheckMap(one, comps); err == nil || !strings.Contains(err.Error(), "component acme_led") || !strings.Contains(err.Error(), "WHOLE_ARCHIVE") {
		t.Errorf("acme_led missing: %v", err)
	}
	if err := fwCheckMap(" .rodata.gogo_board_port_7\n   0x0 0x14 esp-idf/dice/libdice.a(dice_port.c.obj)\n", comps[:1]); err == nil {
		t.Error("an entry's own data is not the section")
	}
}

// -component refuses directories ESP-IDF would confuse: two of one name,
// main or driver, gogo's own components, a path with ';'.
func TestFirmwareComponentPaths(t *testing.T) {
	d := t.TempDir()
	img := writeImg(t, d, "x.ggb", "acme.a")
	mk := func(dir, port string) string {
		p := filepath.Join(d, dir)
		if err := os.MkdirAll(p, 0o755); err != nil {
			t.Fatal(err)
		}
		os.WriteFile(filepath.Join(p, "CMakeLists.txt"), []byte("idf_component_register()\n"), 0o644)
		os.WriteFile(filepath.Join(p, "gogo-driver.json"), []byte(`{"format": 1, "ports": ["`+port+`"]}`), 0o644)
		return p
	}
	a, b := mk("one/acme", "acme.a"), mk("two/acme", "acme.b")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", a, "-component", b, img); err == nil || !strings.Contains(err.Error(), "have one name") {
		t.Errorf("two components named acme: %v", err)
	}
	for _, name := range []string{"main", "driver", "gogo_api", "fatfs"} {
		p := mk(name, "acme.a")
		if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", p, img); err == nil || !strings.Contains(err.Error(), "is gogo's or ESP-IDF's") {
			t.Errorf("a component named %s: %v", name, err)
		}
	}
	for _, path := range []string{"odd/acme dice", "odd/we$ird", "sp ace/acme_y", "dol$lar/acme_z"} {
		p := mk(path, "acme.a")
		if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", p, img); err == nil {
			t.Errorf("-component %q accepted", path)
		}
	}
	semi := mk("semi;colon/acme_x", "acme.a")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", semi, img); err == nil || !strings.Contains(err.Error(), "';'") {
		t.Errorf("a path with ';': %v", err)
	}
	c := mk("three/acme_c", "acme.a")
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", a, "-component", c, img); err == nil || !strings.Contains(err.Error(), "two components") {
		t.Errorf("one port from two components: %v", err)
	}
	if _, _, err := fwRun(t, "-board", "sticks3", "-o", d, "-component", a, img); err != nil {
		t.Errorf("one component: %v", err)
	}
}

// Outside the repository, with no ESP-IDF to look at, the names of
// ESP-IDF's and gogo's components are still refused.
func TestFirmwareComponentNameNoIDF(t *testing.T) {
	d := t.TempDir()
	t.Setenv("IDF_PATH", "")
	t.Setenv("HOME", d)
	t.Chdir(d)
	for _, name := range []string{"freertos", "esp_wifi", "nvs_flash", "lwip", "newlib", "gogo_api", "fatfs", "joltwallet__littlefs", "main", "driver"} {
		if err := fwComponentName(name); err == nil || !strings.Contains(err.Error(), "is gogo's or ESP-IDF's") {
			t.Errorf("%s: %v", name, err)
		}
	}
	for _, name := range []string{"acme dice", "we$ird", "-acme", "acme.dice", ""} {
		if err := fwComponentName(name); err == nil || !strings.Contains(err.Error(), "bad component name") {
			t.Errorf("%q: %v", name, err)
		}
	}
	for _, name := range []string{"acme_dice", "acme-led", "_x", "dice2"} {
		if err := fwComponentName(name); err != nil {
			t.Errorf("%s: %v", name, err)
		}
	}
}

// ble is on by default on both boards and brings its IDF fragment
// (Bluetooth on) before the board's overlay; off, neither.
func TestFirmwareBLE(t *testing.T) {
	d := t.TempDir()
	b := writeImg(t, d, "b.ggb", "ble")
	none := writeImg(t, d, "none.ggb")
	for _, board := range []string{"sticks3", "cardputer"} {
		ov := fwBoards[board].overlay
		out, cfg, err := fwRun(t, "-board", board, "-o", d, none)
		if err != nil || !strings.Contains(cfg, "CONFIG_GOGO_BLE=y\n") || !strings.Contains(out, `"sdkconfig.defaults;sdkconfig.ble;`+ov+";") {
			t.Errorf("%s default: %v\n%s\n%s", board, err, out, cfg)
		}
		out, cfg, err = fwRun(t, "-board", board, "-o", d, "-without", "ble", none)
		if err != nil || !strings.Contains(cfg, "CONFIG_GOGO_BLE=n\n") || strings.Contains(out, "sdkconfig.ble") {
			t.Errorf("%s -without ble: %v\n%s\n%s", board, err, out, cfg)
		}
		if _, _, err := fwRun(t, "-board", board, "-o", d, "-without", "ble", b); err == nil {
			t.Errorf("%s: removing a required ble should fail", board)
		}
	}
}
