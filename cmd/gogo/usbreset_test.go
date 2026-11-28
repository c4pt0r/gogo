package main

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// fakeFailOnce is an esptool that fails to connect on its first run (as
// esptool does on a silent board) and succeeds after; $FAKE_COUNT counts
// the runs.
const fakeFailOnce = `#!/bin/sh
n=$(cat "$FAKE_COUNT" 2>/dev/null || echo 0)
n=$((n + 1))
echo $n > "$FAKE_COUNT"
echo "esptool v5.6.0"
if [ "$n" = 1 ]; then
	echo "A fatal error occurred: Failed to connect to ESP32-S3: No serial data received." >&2
	exit 2
fi
echo "Hash of data verified."
`

func fakeEsptoolScript(t *testing.T) (string, string) {
	t.Helper()
	if _, err := os.Stat("/bin/sh"); err != nil {
		t.Skip("no /bin/sh")
	}
	dir := t.TempDir()
	tool := filepath.Join(dir, "esptool")
	if err := os.WriteFile(tool, []byte(fakeFailOnce), 0o755); err != nil {
		t.Fatal(err)
	}
	count := filepath.Join(dir, "count")
	t.Setenv("FAKE_COUNT", count)
	return tool, count
}

func TestExecEsptool(t *testing.T) {
	tool, _ := fakeEsptoolScript(t)
	var out, errOut bytes.Buffer
	err := execEsptool(tool, []string{"write-flash"}, nil, &out, &errOut)
	if !silentLink(err) {
		t.Errorf("first run: %v, want an esptoolExitError", err)
	}
	// The output is passed through as it is, nothing kept or rewritten.
	if out.String() != "esptool v5.6.0\n" || !strings.Contains(errOut.String(), "No serial data received") {
		t.Errorf("out %q, errOut %q", out.String(), errOut.String())
	}
	if err := execEsptool(tool, nil, nil, io.Discard, io.Discard); err != nil {
		t.Errorf("second run: %v", err)
	}
	// An esptool that does not start is not a candidate for a reset.
	if err := execEsptool(filepath.Join(t.TempDir(), "missing"), nil, nil, io.Discard, io.Discard); err == nil || silentLink(err) {
		t.Errorf("missing esptool: %v", err)
	}
	if !silentLink(fmt.Errorf("gogo push: at byte 128: %w", errNoAnswer)) || silentLink(errors.New("board: connection closed")) {
		t.Error("silentLink misreads wrapped errors")
	}
}

// gogo flash with a real esptool process: it fails, the probe decides.
// config import and rm on a link silent at first: the retry does not print
// the import's lines twice, and rm's "not set" after a reset is success.
func TestConfigRetryIdempotent(t *testing.T) {
	old := boardTimeout
	boardTimeout = 100 * time.Millisecond
	defer func() { boardTimeout = old }()
	cfg := writeFile(t, t.TempDir(), "board.cfg", "wifi.ssid=home\nnode.name=kitchen\n")
	run := func(through int, args ...string) (string, *simBoard, *fakeUSB, error) {
		b := &simBoard{}
		f := &fakeUSB{silent: true}
		opens := 0
		var out bytes.Buffer
		err := configExec(args, configEnv{out: &out, errOut: io.Discard, in: strings.NewReader(""), glob: globOf("/dev/cu.usbmodem1"),
			open: func(string) (io.ReadWriteCloser, error) {
				opens++
				if opens == 1 {
					// through requests get through, then the link goes
					// silent. (A board of its own: simBoard serves one
					// connection at a time.)
					return halfSilentConn(&simBoard{}, through), nil
				}
				return b.conn(), nil
			}, usb: f.env()})
		return out.String(), b, f, err
	}
	out, _, f, err := run(1, "-port", "/dev/cu.usbmodem1", "import", cfg)
	if err != nil || len(f.resets) != 1 {
		t.Fatalf("import: %v, resets %d", err, len(f.resets))
	}
	if out != "set wifi.ssid\nset node.name\nimported 2 keys to board /dev/cu.usbmodem1\n" {
		t.Errorf("import printed %q", out)
	}
	if _, _, f, err := run(0, "-port", "/dev/cu.usbmodem1", "rm", "wifi.ssid"); err != nil || len(f.resets) != 1 {
		t.Errorf("rm after a reset: %v, resets %d", err, len(f.resets))
	}
	// Without a reset in between, "not set" is still an error.
	b := &simBoard{}
	err = configExec([]string{"-port", "/dev/x", "rm", "wifi.ssid"}, configEnv{out: io.Discard, errOut: io.Discard, in: strings.NewReader(""),
		open: func(string) (io.ReadWriteCloser, error) { return b.conn(), nil }})
	if err == nil || err.Error() != "gogo config: wifi.ssid is not set" {
		t.Errorf("rm of an unset key: %v", err)
	}
}

// halfSilentConn is board b's console that answers the first n requests
// and then goes silent.
func halfSilentConn(b *simBoard, n int) io.ReadWriteCloser {
	c := b.conn()
	return &cutConn{ReadWriteCloser: c, left: n}
}

type cutConn struct {
	io.ReadWriteCloser
	left int
}

func (c *cutConn) Write(p []byte) (int, error) {
	if c.left <= 0 {
		return len(p), nil // swallowed: no answer will come
	}
	c.left--
	return c.ReadWriteCloser.Write(p)
}

func TestFlashEsptoolRetryDecision(t *testing.T) {
	app := filepath.Join(t.TempDir(), "app.ggb")
	if err := os.WriteFile(app, fakeImage(32), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, silent := range []bool{true, false} {
		tool, count := fakeEsptoolScript(t)
		usb := &fakeUSB{silent: silent}
		var errOut bytes.Buffer
		fl := flasher{glob: globOf("/dev/cu.usbmodem9"), usb: usb.env(), errOut: &errOut,
			run: func(name string, args []string) error { return execEsptool(name, args, nil, io.Discard, io.Discard) }}
		err := fl.flash([]string{app, "-esptool", tool})
		runs, _ := os.ReadFile(count)
		if silent {
			if err != nil || strings.TrimSpace(string(runs)) != "2" || len(usb.resets) != 1 || errOut.String() != usbResetLine+"\n" {
				t.Errorf("silent board: %v, runs %s, resets %d, %q", err, runs, len(usb.resets), errOut.String())
			}
		} else if err == nil || strings.TrimSpace(string(runs)) != "1" || len(usb.resets) != 0 {
			// A board whose USB answers: esptool's failure is reported, no reset.
			t.Errorf("healthy board: %v, runs %s, resets %d", err, runs, len(usb.resets))
		}
	}
}

// fakeUSB is a usbEnv that records what it is asked.
type fakeUSB struct {
	resets   []string
	holders  []int
	silent   bool
	probeErr error
	probes   int
	failRst  error
	// other: the port is not an Espressif device (describe refuses it).
	other     bool
	holderAsk int
}

func (f *fakeUSB) env() usbEnv {
	return usbEnv{
		reset: func(port string) (string, error) {
			f.resets = append(f.resets, port)
			if f.failRst != nil {
				return "", f.failRst
			}
			return "USB device 303a:1001 at location 0x05100000", nil
		},
		holders: func(string) ([]int, error) { f.holderAsk++; return f.holders, nil },
		describe: func(port string) (usbDevice, error) {
			d := usbDevice{vendor: 0x303a, product: 0x1001, location: 0x05100000}
			if f.other {
				d.vendor = 0x0403
			}
			return d, checkEspressif(port, d)
		},
		wait:   func(string, os.FileInfo) error { return nil },
		probe:  func(string) (bool, error) { f.probes++; return f.silent, f.probeErr },
		getenv: func(string) string { return "" },
	}
}

// failing returns an op that fails with errs in turn, then succeeds.
func failing(errs ...error) (op func() error, calls *int) {
	n := 0
	return func() error {
		n++
		if n <= len(errs) {
			return errs[n-1]
		}
		return nil
	}, &n
}

func TestUSBRetry(t *testing.T) {
	noAnswer := fmt.Errorf("gogo device: %w", errNoAnswer)
	const port = "/dev/cu.usbmodem5101"

	// One failure, a reset, then success.
	f := &fakeUSB{silent: true}
	var errOut bytes.Buffer
	op, calls := failing(noAnswer)
	if err := newUSBRecovery(f.env(), false, &errOut).retry(port, op); err != nil {
		t.Fatalf("retry: %v", err)
	}
	if *calls != 2 || len(f.resets) != 1 || f.resets[0] != port {
		t.Errorf("calls %d, resets %q", *calls, f.resets)
	}
	if errOut.String() != usbResetLine+"\n" {
		t.Errorf("printed %q", errOut.String())
	}
	// A device that answers the probe (no gogo firmware, restarting) is
	// never reset: the original error, alone, nothing printed.
	f = &fakeUSB{}
	errOut.Reset()
	op, calls = failing(noAnswer)
	if err := newUSBRecovery(f.env(), false, &errOut).retry(port, op); err != noAnswer || *calls != 1 || len(f.resets) != 0 || errOut.Len() != 0 || f.probes != 1 {
		t.Errorf("probe passed: %v, calls %d, resets %d, printed %q", err, *calls, len(f.resets), errOut.String())
	}
	// A probe that cannot run (no permission): no reset, its reason as the hint.
	f = &fakeUSB{probeErr: errors.New("no permission to reach it: allow it with a udev rule")}
	op, calls = failing(noAnswer)
	err := newUSBRecovery(f.env(), false, io.Discard).retry(port, op)
	if err == nil || !errors.Is(err, errNoAnswer) || !strings.Contains(err.Error(), "udev rule") || *calls != 1 || len(f.resets) != 0 {
		t.Errorf("probe failed: %v, calls %d, resets %d", err, *calls, len(f.resets))
	}

	// esptool that failed on a silent device is retried the same way.
	f = &fakeUSB{silent: true}
	op, calls = failing(esptoolExitError{errors.New("exit status 2")})
	if err := newUSBRecovery(f.env(), false, io.Discard).retry(port, op); err != nil || *calls != 2 || len(f.resets) != 1 {
		t.Errorf("esptool: %v, calls %d, resets %d", err, *calls, len(f.resets))
	}

	// Still silent after the reset: the first error and a hint; one reset.
	f = &fakeUSB{silent: true}
	op, calls = failing(noAnswer, noAnswer, noAnswer)
	err = newUSBRecovery(f.env(), false, io.Discard).retry(port, op)
	if err == nil || !strings.HasPrefix(err.Error(), noAnswer.Error()+"\n") || !strings.Contains(err.Error(), "unplug the board") || *calls != 2 || len(f.resets) != 1 {
		t.Errorf("still silent: %v, calls %d, resets %d", err, *calls, len(f.resets))
	}
	// The retry failing otherwise reports that failure.
	other := errors.New("gogo device: board: bad key")
	op, _ = failing(noAnswer, other)
	if err := newUSBRecovery((&fakeUSB{silent: true}).env(), false, io.Discard).retry(port, op); err != other {
		t.Errorf("other second failure: %v", err)
	}

	// Another failure is not retried.
	f = &fakeUSB{}
	op, calls = failing(other)
	if err := newUSBRecovery(f.env(), false, io.Discard).retry(port, op); err != other || *calls != 1 || len(f.resets) != 0 {
		t.Errorf("other failure: %v, calls %d, resets %d", err, *calls, len(f.resets))
	}

	// No reset on this OS (the zero usbEnv): the error and the replug hint.
	op, calls = failing(noAnswer)
	err = newUSBRecovery(usbEnv{}, false, io.Discard).retry(port, op)
	if err == nil || !errors.Is(err, errNoAnswer) || !strings.Contains(err.Error(), "unplug the board and plug it in again") || *calls != 1 {
		t.Errorf("no reset available: %v, calls %d", err, *calls)
	}

	// An esptool failure where no reset can happen (not on this OS, or
	// turned off) is reported alone: it is most likely not the USB link.
	esptoolFail := esptoolExitError{errors.New("exit status 2")}
	for _, off := range []bool{false, true} {
		env := usbEnv{}
		if off {
			env = (&fakeUSB{silent: true}).env()
		}
		op, calls = failing(esptoolFail)
		if err := newUSBRecovery(env, off, io.Discard).retry(port, op); err != error(esptoolFail) || *calls != 1 {
			t.Errorf("esptool, no reset possible (off %v): %v, calls %d", off, err, *calls)
		}
	}

	// The reset failing (no permission): the error and the reset's hint.
	f = &fakeUSB{silent: true, failRst: errors.New("no permission to reset it: allow it with a udev rule")}
	op, calls = failing(noAnswer)
	err = newUSBRecovery(f.env(), false, io.Discard).retry(port, op)
	if err == nil || !strings.Contains(err.Error(), "udev rule") || *calls != 1 {
		t.Errorf("reset failed: %v, calls %d", err, *calls)
	}

	// Turned off, by the flag or the environment: no reset, a hint.
	for _, viaEnv := range []bool{false, true} {
		f = &fakeUSB{}
		env := f.env()
		if viaEnv {
			env.getenv = func(k string) string {
				if k == usbResetEnvVar {
					return "1"
				}
				return ""
			}
		}
		op, calls = failing(noAnswer)
		err = newUSBRecovery(env, !viaEnv, io.Discard).retry(port, op)
		if err == nil || !strings.Contains(err.Error(), "gogo device usb-reset") || *calls != 1 || len(f.resets) != 0 {
			t.Errorf("off (env %v): %v, calls %d, resets %d", viaEnv, err, *calls, len(f.resets))
		}
	}
	// GOGO_NO_USB_RESET=0 does not turn it off.
	env := f.env()
	env.getenv = func(string) string { return "0" }
	if newUSBRecovery(env, false, io.Discard).off {
		t.Error("GOGO_NO_USB_RESET=0 turned the reset off")
	}

	// Another program has the port: no reset.
	f = &fakeUSB{silent: true, holders: []int{4242}}
	op, calls = failing(noAnswer)
	err = newUSBRecovery(f.env(), false, io.Discard).retry(port, op)
	if err == nil || !strings.Contains(err.Error(), "pid 4242") || *calls != 1 || len(f.resets) != 0 {
		t.Errorf("port held: %v, calls %d, resets %d", err, *calls, len(f.resets))
	}

	// A refused or failed reset is not a reset: a later recover of the
	// same command (setup's steps share one) does not claim one, and does
	// not probe again.
	for _, held := range []bool{true, false} {
		f = &fakeUSB{silent: true}
		if held {
			f.holders = []int{4242}
		} else {
			f.failRst = errors.New("no permission to reset it")
		}
		r := newUSBRecovery(f.env(), false, io.Discard)
		first := r.recover(port)
		second := r.recover(port)
		if first == nil || second == nil || second.Error() != first.Error() || strings.Contains(second.Error(), "after a USB bus reset") || f.probes != 1 {
			t.Errorf("held %v: first %v, second %v, probes %d", held, first, second, f.probes)
		}
	}
}

// A push to a board whose link is silent at first: one reset, then the push.
func TestPushRecoversSilentLink(t *testing.T) {
	app := writeImg(t, t.TempDir(), "app.ggb", strings.Split(strings.Repeat("drv,", 50), ",")[:50]...)
	img := readFile(t, app)
	b := &simBoard{}
	f := &fakeUSB{silent: true}
	opens := 0
	var out, errOut bytes.Buffer
	err := pushMain([]string{"-timeout", "0.1", app}, pushEnv{out: &out, errOut: &errOut, glob: globOf("/dev/cu.usbmodem1"),
		open: func(string) (io.ReadWriteCloser, error) {
			opens++
			if opens == 1 {
				return silentConn(), nil
			}
			return b.conn(), nil
		}, usb: f.env()})
	if err != nil {
		t.Fatal(err)
	}
	if opens != 2 || len(f.resets) != 1 || len(img) <= pushChunk || !bytes.Equal(b.files["/flash/app.ggb"], img) {
		t.Errorf("opens %d, resets %d, pushed %d bytes", opens, len(f.resets), len(b.files["/flash/app.ggb"]))
	}
	if !strings.Contains(errOut.String(), usbResetLine) || !strings.Contains(out.String(), "pushed") {
		t.Errorf("out %q, errOut %q", out.String(), errOut.String())
	}
	// -no-usb-reset: the push fails at once, with the hint.
	f = &fakeUSB{silent: true}
	err = pushMain([]string{"-timeout", "0.1", "-no-usb-reset", app}, pushEnv{out: &out, errOut: &errOut, glob: globOf("/dev/cu.usbmodem1"),
		open: func(string) (io.ReadWriteCloser, error) { return silentConn(), nil }, usb: f.env()})
	if err == nil || !strings.Contains(err.Error(), "no answer from the board") || !strings.Contains(err.Error(), "-no-usb-reset") || len(f.resets) != 0 {
		t.Errorf("-no-usb-reset: %v, resets %d", err, len(f.resets))
	}
}

// silentConn is a port that takes everything and never answers.
func silentConn() io.ReadWriteCloser {
	r, w := io.Pipe()
	return struct {
		io.Reader
		io.Writer
		io.Closer
	}{r, io.Discard, w}
}

// gogo flash retries esptool once when it could not reach the chip.
func TestFlashRecoversSilentLink(t *testing.T) {
	dir := t.TempDir()
	app := filepath.Join(dir, "app.ggb")
	if err := os.WriteFile(app, fakeImage(32), 0o644); err != nil {
		t.Fatal(err)
	}
	usb := &fakeUSB{silent: true}
	runs := 0
	fl := flasher{glob: globOf("/dev/cu.usbmodem9"), usb: usb.env(), errOut: io.Discard,
		run: func(string, []string) error {
			runs++
			if runs == 1 {
				return esptoolExitError{errors.New("exit status 2")}
			}
			return nil
		}}
	if err := fl.flash([]string{app, "-esptool", "/x/esptool"}); err != nil || runs != 2 || len(usb.resets) != 1 {
		t.Errorf("flash: %v, runs %d, resets %d", err, runs, len(usb.resets))
	}
	// A failure that is not esptool's exit status (it did not start) is
	// not retried.
	runs, usb.resets = 0, nil
	fl.run = func(string, []string) error { runs++; return errors.New("exit status 2") }
	if err := fl.flash([]string{app, "-esptool", "/x/esptool"}); err == nil || runs != 1 || len(usb.resets) != 0 {
		t.Errorf("write failure: %v, runs %d, resets %d", err, runs, len(usb.resets))
	}
}

// gogo monitor resets a silent link only when the capture got nothing and
// the USB device fails the probe.
func TestMonitorRecoversSilentLink(t *testing.T) {
	var probeErr error
	run := func(silent bool, outputs ...string) (string, string, *fakeUSB, error) {
		f := &fakeUSB{silent: silent, probeErr: probeErr}
		opens := 0
		var out, errOut bytes.Buffer
		err := monitorRun(monitorOpts{port: "/dev/cu.usbmodem9", dur: 50 * time.Millisecond}, monitorEnv{
			open: func(string) (io.ReadWriteCloser, error) {
				s := outputs[opens]
				opens++
				return struct {
					io.Reader
					io.Writer
					io.Closer
				}{strings.NewReader(s), io.Discard, io.NopCloser(nil)}, nil
			},
			out: &out, errOut: &errOut, usb: f.env(),
		})
		return out.String(), errOut.String(), f, err
	}
	if out, errOut, f, err := run(true, "", "boot\n"); err != nil || out != "boot\n" || len(f.resets) != 1 || errOut != usbResetLine+"\n" {
		t.Errorf("silent: %q %q %d %v", out, errOut, len(f.resets), err)
	}
	if out, _, f, err := run(true, "hello\n"); err != nil || out != "hello\n" || len(f.resets) != 0 {
		t.Errorf("output: %q %d %v", out, len(f.resets), err)
	}
	// A quiet program on a healthy link: nothing to recover.
	if out, _, f, err := run(false, ""); err != nil || out != "" || len(f.resets) != 0 {
		t.Errorf("quiet: %q %d %v", out, len(f.resets), err)
	}
	// A link gogo cannot probe is taken for a quiet program too.
	probeErr = errors.New("no permission")
	if out, errOut, f, err := run(true, ""); err != nil || out != "" || errOut != "" || len(f.resets) != 0 {
		t.Errorf("unprobed: %q %q %d %v", out, errOut, len(f.resets), err)
	}
}

func TestWaitPort(t *testing.T) {
	dir := t.TempDir()
	port := filepath.Join(dir, "cu.usbmodem1")
	mk := func() {
		if err := os.WriteFile(port, nil, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	// steps[i] runs at the i-th sleep: the device's node coming and going.
	run := func(before bool, ready func(string) bool, steps ...func()) (error, time.Duration) {
		mk()
		var fi os.FileInfo
		if before {
			fi, _ = os.Stat(port)
		}
		var slept time.Duration
		n := 0
		sleep := func(d time.Duration) {
			slept += d
			if n < len(steps) && steps[n] != nil {
				steps[n]()
			}
			n++
		}
		return waitPort(port, fi, os.Stat, ready, sleep), slept
	}
	always := func(string) bool { return true }
	gone := func() { os.Remove(port) }
	back := func() { mk() }
	// macOS: there for a while, gone, back.
	if err, _ := run(true, always, nil, nil, gone, nil, back); err != nil {
		t.Errorf("removed and back: %v", err)
	}
	// Linux: the tty replaced by a new node (a new inode) at once.
	if err, _ := run(true, always, func() { os.Remove(port); writeFile(t, dir, "other", ""); mk() }); err != nil {
		t.Errorf("replaced: %v", err)
	}
	// The old node is not taken for the new one while it lasts (2 s).
	if err, slept := run(true, always); err != nil || slept < 2*time.Second {
		t.Errorf("kept: %v after %v", err, slept)
	}
	// Back, but not usable yet (udev): waited for.
	tries := 0
	if err, _ := run(true, func(string) bool { tries++; return tries > 3 }, gone, back); err != nil || tries != 4 {
		t.Errorf("not ready: %v, %d tries", err, tries)
	}
	// Never back.
	if err, slept := run(true, always, gone); err == nil || !strings.Contains(err.Error(), "did not come back") || slept > 7*time.Second {
		t.Errorf("never back: %v after %v", err, slept)
	}
}

// A fake sysfs: a ttyACM (cdc_acm: device is the interface), a ttyUSB
// (usb-serial: device is below the interface), a platform UART and a
// non-Espressif device.
func TestSysfsUSBDevice(t *testing.T) {
	sys := t.TempDir()
	mk := func(dir string, files map[string]string) {
		if err := os.MkdirAll(filepath.Join(sys, dir), 0o755); err != nil {
			t.Fatal(err)
		}
		for k, v := range files {
			writeFile(t, filepath.Join(sys, dir), k, v)
		}
	}
	link := func(tty, target string) {
		if err := os.MkdirAll(filepath.Join(sys, "class", "tty", tty), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Symlink(filepath.Join("..", "..", "..", target), filepath.Join(sys, "class", "tty", tty, "device")); err != nil {
			t.Fatal(err)
		}
	}
	usbDev := "devices/pci0000:00/0000:00:14.0/usb3/3-2"
	mk(usbDev, map[string]string{"busnum": "3\n", "devnum": "17\n", "idVendor": "303a\n", "idProduct": "1001\n"})
	mk(usbDev+"/3-2:1.0", map[string]string{"bInterfaceNumber": "00\n"})
	link("ttyACM0", usbDev+"/3-2:1.0")
	ftdi := "devices/pci0000:00/0000:00:14.0/usb1/1-1"
	mk(ftdi, map[string]string{"busnum": "1\n", "devnum": "4\n", "idVendor": "0403\n", "idProduct": "6001\n"})
	mk(ftdi+"/1-1:1.0/ttyUSB0", nil)
	link("ttyUSB0", ftdi+"/1-1:1.0/ttyUSB0")
	mk("devices/platform/serial8250/tty/ttyS0", nil)
	link("ttyS0", "devices/platform/serial8250")

	d, err := sysfsUSBDevice(sys, "ttyACM0")
	if err != nil || d.vendor != 0x303a || d.product != 0x1001 || d.bus != 3 || d.addr != 17 {
		t.Errorf("ttyACM0: %+v %v", d, err)
	}
	if err := checkEspressif("/dev/ttyACM0", d); err != nil {
		t.Errorf("ttyACM0 refused: %v", err)
	}
	if got := d.String(); got != "USB device 303a:1001 on bus 3, device 17" {
		t.Errorf("String = %q", got)
	}
	d, err = sysfsUSBDevice(sys, "ttyUSB0")
	if err != nil || d.vendor != 0x0403 || d.bus != 1 || d.addr != 4 {
		t.Errorf("ttyUSB0: %+v %v", d, err)
	}
	if err := checkEspressif("/dev/ttyUSB0", d); err == nil || !strings.Contains(err.Error(), "not an Espressif board") {
		t.Errorf("FTDI not refused: %v", err)
	}
	if _, err := sysfsUSBDevice(sys, "ttyS0"); err == nil || !strings.Contains(err.Error(), "not on a USB device") {
		t.Errorf("ttyS0: %v", err)
	}
	if _, err := sysfsUSBDevice(sys, "ttyACM9"); err == nil {
		t.Error("missing tty found")
	}
	mac := usbDevice{vendor: 0x303a, product: 0x1001, location: 0x05100000}
	if got := mac.String(); got != "USB device 303a:1001 at location 0x05100000" {
		t.Errorf("String = %q", got)
	}
}

func TestCheckDeviceDescriptor(t *testing.T) {
	// The StickS3's: USB 2.0, class EF/02/01, 303a:1001.
	d := []byte{18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64, 0x3a, 0x30, 0x01, 0x10, 0x01, 0x01, 1, 2, 3, 1}
	if err := checkDeviceDescriptor(d, espressifVID); err != nil {
		t.Errorf("StickS3: %v", err)
	}
	if err := checkDeviceDescriptor(d, 0x0403); err == nil || !strings.Contains(err.Error(), "re-enumerated") {
		t.Errorf("other vendor: %v", err)
	}
	if err := checkDeviceDescriptor(d[:10], espressifVID); err == nil {
		t.Error("short descriptor accepted")
	}
	bad := append([]byte{}, d...)
	bad[1] = 2 // a configuration descriptor
	if err := checkDeviceDescriptor(bad, espressifVID); err == nil {
		t.Error("configuration descriptor accepted")
	}
}

func TestProcHolders(t *testing.T) {
	proc := t.TempDir()
	fd := func(pid, n, target string) {
		dir := filepath.Join(proc, pid, "fd")
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Symlink(target, filepath.Join(dir, n)); err != nil {
			t.Fatal(err)
		}
	}
	fd("100", "0", "/dev/null")
	fd("100", "5", "/dev/ttyACM0")
	fd("100", "6", "/dev/ttyACM0")
	fd("200", "3", "/dev/ttyACM1")
	fd("300", "4", "/dev/ttyACM0") // ourselves
	fd("50", "4", "/dev/ttyACM0")
	if err := os.MkdirAll(filepath.Join(proc, "self"), 0o755); err != nil {
		t.Fatal(err)
	}
	if got := fmt.Sprint(procHolders(proc, "/dev/ttyACM0", 300)); got != "[50 100]" {
		t.Errorf("holders = %s", got)
	}
	if got := procHolders(proc, "/dev/ttyACM7", 300); len(got) != 0 {
		t.Errorf("holders of a free port = %v", got)
	}
}

func TestParseLsofPids(t *testing.T) {
	pids, err := parseLsofPids([]byte("96625\n123\n96625\n7\n"), 123)
	if err != nil || fmt.Sprint(pids) != "[7 96625]" {
		t.Errorf("pids %v, %v", pids, err)
	}
	if pids, err := parseLsofPids(nil, 1); err != nil || len(pids) != 0 {
		t.Errorf("empty: %v %v", pids, err)
	}
	if _, err := parseLsofPids([]byte("lsof: WARNING\n"), 1); err == nil {
		t.Error("garbage accepted")
	}
}

// lsofHolders with fake lsof scripts: what it lists, and every way of
// failing, which must read as "unknown" (an error), never as "free".
func TestLsofHolders(t *testing.T) {
	if _, err := os.Stat("/bin/sh"); err != nil {
		t.Skip("no /bin/sh")
	}
	dir := t.TempDir()
	port := writeFile(t, dir, "cu.usbmodem1", "")
	lsof := func(body string) string {
		p := filepath.Join(t.TempDir(), "lsof")
		if err := os.WriteFile(p, []byte("#!/bin/sh\n"+body), 0o755); err != nil {
			t.Fatal(err)
		}
		return p
	}
	cases := []struct {
		name, body string
		want       string // the pids, or "error"
	}{
		{"held", "echo 42; echo 7; echo 99; exit 0", "[7 42]"},
		{"held, twin unopened", "echo 42; exit 1", "[42]"},
		{"free", "exit 1", "[]"},
		{"failing lsof", "echo 'lsof: status error on x: No such file or directory' >&2; exit 1", "error"},
		{"warning with pids", "echo 42; echo 'lsof: WARNING: can't stat() nfs file system' >&2; exit 1", "error"},
		{"other status", "exit 2", "error"},
		{"garbage", "echo hello; exit 0", "error"},
		{"hangs", "exec sleep 10", "error"},
	}
	for _, c := range cases {
		start := time.Now()
		pids, err := lsofHolders(lsof(c.body), []string{port, filepath.Join(dir, "tty.missing")}, 99, 300*time.Millisecond)
		got := fmt.Sprint(pids)
		if pids == nil {
			got = "[]"
		}
		if err != nil {
			got = "error"
		}
		if got != c.want {
			t.Errorf("%s: %v %v, want %s", c.name, pids, err, c.want)
		}
		if time.Since(start) > 3*time.Second {
			t.Errorf("%s: took %v", c.name, time.Since(start))
		}
	}
	// A failing lsof means no reset: recover refuses.
	f := &fakeUSB{silent: true}
	env := f.env()
	env.holders = func(p string) ([]int, error) {
		return lsofHolders(lsof("echo boom >&2; exit 1"), []string{p}, 1, time.Second)
	}
	err := newUSBRecovery(env, false, io.Discard).recover(port)
	if err == nil || !strings.Contains(err.Error(), "cannot tell whether another program uses") || len(f.resets) != 0 {
		t.Errorf("lsof failure: %v, resets %d", err, len(f.resets))
	}
}

func TestDeviceUSBReset(t *testing.T) {
	f := &fakeUSB{}
	var out bytes.Buffer
	err := deviceMain([]string{"usb-reset", "-port", "/dev/cu.usbmodem5101"}, deviceEnv{out: &out, errOut: io.Discard,
		open: func(string) (io.ReadWriteCloser, error) { t.Fatal("usb-reset opened the port"); return nil, nil }, usb: f.env()})
	if err != nil || len(f.resets) != 1 || !strings.Contains(out.String(), "reset USB device 303a:1001") || !strings.Contains(out.String(), "is back") {
		t.Errorf("usb-reset: %v, resets %d, out %q", err, len(f.resets), out.String())
	}
	f = &fakeUSB{holders: []int{77}}
	err = deviceMain([]string{"-port", "/dev/cu.usbmodem5101", "usb-reset"}, deviceEnv{out: io.Discard, errOut: io.Discard, usb: f.env()})
	if err == nil || !strings.Contains(err.Error(), "pid 77") || len(f.resets) != 0 {
		t.Errorf("held port: %v, resets %d", err, len(f.resets))
	}
	// Many holders: a few pids and a count.
	f = &fakeUSB{}
	for p := 1; p <= 800; p++ {
		f.holders = append(f.holders, p)
	}
	err = deviceMain([]string{"-port", "/dev/cu.usbmodem5101", "usb-reset"}, deviceEnv{out: io.Discard, errOut: io.Discard, usb: f.env()})
	if err == nil || !strings.Contains(err.Error(), "pid 1, 2, 3, 4, 5, 6, 7, 8, and 792 more)") || len(f.resets) != 0 {
		t.Errorf("800 holders: %v", err)
	}
	// Not an Espressif device: said first, whoever holds it.
	f = &fakeUSB{other: true, holders: []int{77}}
	err = deviceMain([]string{"-port", "/dev/cu.usbserial1", "usb-reset"}, deviceEnv{out: io.Discard, errOut: io.Discard, usb: f.env()})
	if err == nil || !strings.Contains(err.Error(), "not an Espressif board") || strings.Contains(err.Error(), "pid 77") || f.holderAsk != 0 || len(f.resets) != 0 {
		t.Errorf("not Espressif: %v, holders asked %d", err, f.holderAsk)
	}
	err = deviceMain([]string{"-port", "/dev/cu.usbmodem5101", "usb-reset"}, deviceEnv{out: io.Discard, errOut: io.Discard})
	if err == nil || !strings.Contains(err.Error(), "unplug the board") {
		t.Errorf("no reset on this OS: %v", err)
	}
}
