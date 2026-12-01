package main

import (
	"path/filepath"
	"strings"
	"testing"
)

// A single .gg file is a program: in the current directory or elsewhere,
// by a relative or an absolute path, importing gogo libraries and packages
// of its directory (named with the directory's name first); a #! file
// without .gg counts too.
func TestBuildSingleFile(t *testing.T) {
	work := filepath.Join(t.TempDir(), "proj")
	writeFiles(t, work, map[string]string{
		"hello.gg":     "package main\n\nimport \"gogo/fmt\"\n\nfunc main() { fmt.Println(\"hi\") }\n",
		"other.gg":     "package main\n\nfunc main() { println(\"other\") }\n",
		"pkg.gg":       "package main\n\nimport \"proj/util\"\n\nfunc main() { println(util.One()) }\n",
		"util/util.gg": "package util\n\nfunc One() int { return 1 }\n",
		"tool":         "#!/usr/bin/env -S gogo run\npackage main\n\nfunc main() {}\n",
	})
	out := t.TempDir()
	t.Chdir(work)
	for _, target := range []string{"hello.gg", "./other.gg", "pkg.gg", filepath.Join(work, "hello.gg"), "tool"} {
		if err := build([]string{"-o", filepath.Join(out, "a.ggb"), target}); err != nil {
			t.Errorf("gogo build %s: %v", target, err)
		}
	}
	// From another directory too.
	t.Chdir(filepath.Dir(work))
	if err := build([]string{"-o", filepath.Join(out, "a.ggb"), "proj/pkg.gg"}); err != nil {
		t.Errorf("gogo build proj/pkg.gg: %v", err)
	}
}

// The beginner's mistakes get plain errors that lead with the fix.
func TestBuildSingleFileMistakes(t *testing.T) {
	work := filepath.Join(t.TempDir(), "proj")
	writeFiles(t, work, map[string]string{
		"fmt.gg":        "package main\n\nimport \"fmt\"\n\nfunc main() { fmt.Println(\"hi\") }\n",
		"util.gg":       "package main\n\nimport \"util\"\n\nfunc main() { println(util.One()) }\n",
		"util/util.gg":  "package util\n\nfunc One() int { return 1 }\n",
		"two/helper.gg": "package main\n\nfunc helper() int { return 1 }\n",
		"two/main.gg":   "package main\n\nfunc main() { println(helper()) }\n",
		"mains/a.gg":    "package main\n\nfunc main() {}\n",
		"mains/b.gg":    "package main\n\nfunc main() {}\n",
		"lib.gg":        "package lib\n\nfunc main() {}\n",
	})
	out := filepath.Join(t.TempDir(), "a.ggb")
	t.Chdir(work)
	cases := []struct {
		target string
		want   []string
	}{
		{"fmt.gg", []string{`fmt.gg:3:8: gogo: import "fmt": package not found: use "gogo/fmt"`}},
		{"util.gg", []string{`util.gg:3:8: gogo: import "util": package not found: use "proj/util"`}},
		// A file is compiled alone, without the files next to it.
		{filepath.Join("two", "main.gg"), []string{"undefined: helper", "gogo: note: " + filepath.Join("two", "main.gg") + " is compiled alone; the other .gg files in two (helper.gg) are not part of it", "give the directory instead: two"}},
		// A directory is one program.
		{"mains", []string{"main redeclared", "gogo: note: all the .gg files in mains are compiled together as one program, so only one may have func main"}},
		{"lib.gg", []string{"package lib not supported (want package main: a program is package main"}},
		{"missing.gg", []string{"gogo build: missing.gg: no such file or directory (want a .gg file"}},
	}
	for _, c := range cases {
		err := build([]string{"-o", out, c.target})
		if err == nil {
			t.Errorf("gogo build %s: no error", c.target)
			continue
		}
		for _, w := range c.want {
			if !strings.Contains(err.Error(), w) {
				t.Errorf("gogo build %s: %v\nlacks %q", c.target, err, w)
			}
		}
	}
	// The directory builds what the file alone cannot.
	if err := build([]string{"-o", out, "two"}); err != nil {
		t.Errorf("gogo build two: %v", err)
	}
	if code, err := runCmd([]string{"missing.gg"}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "gogo run: missing.gg: no such file or directory") {
		t.Errorf("gogo run missing.gg: %d %v", code, err)
	}
}

// A file that is neither source (.gg or #!) nor an image is a plain usage
// error, not the VM's "size is not a multiple of 4".
func TestRunNotAProgram(t *testing.T) {
	dir := t.TempDir()
	notes := filepath.Join(dir, "notes.txt")
	writeFiles(t, dir, map[string]string{"notes.txt": "hello\n"})
	code, err := runCmd([]string{notes})
	if code != exitUsage || err == nil || !strings.Contains(err.Error(), "notes.txt: not a gogo program: want a .gg file") {
		t.Errorf("gogo run notes.txt: %d %v", code, err)
	}
}
