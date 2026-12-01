package main

import (
	"errors"
	"flag"
	"strings"
	"testing"
)

// The overview names every command once, in a group, and says how to get
// a command's help and that a single file is a program.
func TestHelpOverview(t *testing.T) {
	text := overview()
	seen := map[string]int{}
	for _, g := range helpGroups {
		if !strings.Contains(text, "\n"+g.title+":\n") {
			t.Errorf("overview lacks group %q", g.title)
		}
		for _, name := range g.cmds {
			seen[name]++
		}
	}
	for _, c := range commands {
		if seen[c.name] != 1 {
			t.Errorf("command %s is in %d groups", c.name, seen[c.name])
		}
		if !strings.Contains(text, "\n  "+c.name+" ") || c.summary == "" {
			t.Errorf("overview lacks a line for %s", c.name)
		}
	}
	for _, want := range []string{"usage: gogo <command>", "gogo run hello.gg", "Run 'gogo help <command>'"} {
		if !strings.Contains(text, want) {
			t.Errorf("overview lacks %q", want)
		}
	}
	for _, args := range [][]string{{"-h"}, {"--help"}, {"-help"}, {"help"}} {
		var help helpError
		if err := run(args); !errors.As(err, &help) || help.usage != text {
			t.Errorf("gogo %v: %v, want the overview", args, err)
		}
	}
	// gogo without arguments prints it as an error (exit 1).
	if err := run(nil); err == nil || err.Error() != text || errors.As(err, new(helpError)) {
		t.Errorf("gogo: %v", err)
	}
}

// commandHelp runs `gogo <name> -h` and returns the help request and the
// flag set the command parsed with (nil for none).
func commandHelp(t *testing.T, name string, h string) (helpError, *flag.FlagSet) {
	t.Helper()
	var fs *flag.FlagSet
	newFlagsHook = func(f *flag.FlagSet) { fs = f }
	defer func() { newFlagsHook = nil }()
	var err error
	if name == "run" {
		_, err = runCmd([]string{h})
	} else {
		err = run([]string{name, h})
	}
	var help helpError
	if !errors.As(err, &help) {
		t.Fatalf("gogo %s %s: %v, want help", name, h, err)
	}
	return help, fs
}

// Every command's help has its usage, a description and examples, and
// lists exactly the flags the command defines (old names excepted), with
// the default of each flag that has one; -h and --help ask for it.
func TestHelpListsEveryFlag(t *testing.T) {
	hidden := map[string]bool{"monitor -t": true} // deprecated: -timeout
	for _, c := range commands {
		if c.name == "help" {
			continue
		}
		t.Run(c.name, func(t *testing.T) {
			help, fs := commandHelp(t, c.name, "-h")
			if help.cmd != c.name {
				t.Errorf("help for %q, want %q", help.cmd, c.name)
			}
			if h2, _ := commandHelp(t, c.name, "--help"); h2.cmd != c.name {
				t.Errorf("--help: help for %q", h2.cmd)
			}
			text := helpText(c)
			if !strings.HasPrefix(text, "usage: gogo "+c.name) || c.text == "" || len(c.examples) == 0 {
				t.Errorf("help of %s lacks the usage, a description or examples:\n%s", c.name, text)
			}
			documented := map[string]flagHelp{}
			for _, f := range c.flags {
				for _, n := range f.names {
					documented[n] = f
				}
			}
			defined := map[string]bool{}
			if fs != nil {
				fs.VisitAll(func(f *flag.Flag) {
					defined[f.Name] = true
					if hidden[c.name+" -"+f.Name] {
						return
					}
					d, ok := documented[f.Name]
					if !ok {
						t.Errorf("flag -%s is not in the help", f.Name)
						return
					}
					if def := f.DefValue; def != "" && def != "false" && !strings.Contains(d.text, "default") {
						t.Errorf("flag -%s (default %s): the help does not give its default", f.Name, def)
					}
				})
			}
			for n := range documented {
				if !defined[n] {
					t.Errorf("the help lists -%s, which %s does not define", n, c.name)
				}
			}
		})
	}
}

func TestHelpCommand(t *testing.T) {
	var help helpError
	if err := run([]string{"help", "run"}); !errors.As(err, &help) {
		t.Fatalf("gogo help run: %v", err)
	}
	for _, want := range []string{"usage: gogo run [flags] <file.gg|dir|file.ggb> [args...]", "single source file, compiled alone", "Flags:\n  -path dirs", "Examples:\n  gogo run hello.gg", `write "gogo/fmt", not`} {
		if !strings.Contains(help.usage, want) {
			t.Errorf("gogo help run lacks %q:\n%s", want, help.usage)
		}
	}
	if err := run([]string{"help", "nope"}); err == nil || errors.As(err, new(helpError)) || !strings.Contains(err.Error(), `gogo help: unknown command "nope"`) {
		t.Errorf("gogo help nope: %v", err)
	}
	if err := run([]string{"help", "run", "build"}); err == nil || errors.As(err, new(helpError)) {
		t.Errorf("gogo help run build: %v", err)
	}
}

func TestUnknownCommand(t *testing.T) {
	cases := []struct{ cmd, want string }{
		{"bulid", `gogo: unknown command "bulid" (did you mean "build"?)` + "\nRun 'gogo help' for the list of commands."},
		{"xyzzy", `gogo: unknown command "xyzzy"` + "\nRun 'gogo help' for the list of commands."},
		{"hello.gg", `gogo: unknown command "hello.gg"` + "\nTo run a program: gogo run hello.gg\nRun 'gogo help' for the list of commands."},
	}
	for _, c := range cases {
		if err := run([]string{c.cmd}); err == nil || err.Error() != c.want {
			t.Errorf("gogo %s: %v\nwant %s", c.cmd, err, c.want)
		}
	}
}

// A usage mistake names it, prints the usage line and where the help is.
func TestUsageErrorPointsToHelp(t *testing.T) {
	cases := []struct {
		args []string
		want string
	}{
		{[]string{"build"}, "gogo build: want one directory or .gg file\nusage: gogo build [flags] <file.gg|dir>\nRun 'gogo help build' for details."},
		{[]string{"build", "-bogus", "x"}, "gogo build: flag provided but not defined: -bogus\nusage: gogo build [flags] <file.gg|dir>\nRun 'gogo help build' for details."},
		{[]string{"version", "x"}, "gogo version: no arguments expected\nusage: gogo version\nRun 'gogo help version' for details."},
	}
	for _, c := range cases {
		if err := run(c.args); err == nil || err.Error() != c.want {
			t.Errorf("gogo %v: %v\nwant %s", c.args, err, c.want)
		}
	}
	if _, err := runCmd([]string{"--bogus", "x.gg"}); err == nil || !strings.HasSuffix(err.Error(), "\nRun 'gogo help run' for details.") {
		t.Errorf("gogo run --bogus: %v", err)
	}
}
