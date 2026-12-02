// Package lib carries the gogo standard library sources, embedded into the
// compiler (see README.md for the package table). It is package gogotools/lib
// of the repository's module; its only Go file is this one; the library
// itself is gogo source (.gg), which the host Go toolchain does not read.
package lib

import "embed"

// StubFS holds the gogo source of the gogo libraries, one directory per
// package: gogo/<name> lives in <name>/*.gg (gogo/net in net/). actor/,
// port/, bytes/, net/, gpio/, fs/, kbd/, power/, code/, imu/, ir/, audio/,
// screen/, sys/, math/, maps/ and fmt/ are system packages, whose //gogo:builtin declarations
// the compiler replaces with VM instructions; the others (errors/,
// supervisor/, strings/, strconv/, dhcp/, dns/, resolve/, http/, sntp/, kv/,
// ringlog/, journal/, imulog/, wav/, sound/, irproto/, tui/, json/) are libraries written in the
// gogo subset and compiled into every image that imports them. Libraries
// may import the system packages and other libraries, without cycles.
//
//go:embed */*.gg
var StubFS embed.FS
