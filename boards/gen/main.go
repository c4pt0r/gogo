// Command gen writes the built-in board profiles' C tables
// (boards.GenerateC) to platform/linux/boards_gen.c. Run it with
// 'go generate ./boards' from the repository root.
package main

import (
	"log"
	"os"
	"path/filepath"

	"gogotools/boards"
)

func main() {
	out, err := boards.GenerateC()
	if err != nil {
		log.Fatal(err)
	}
	// go generate runs in the package's directory (boards/).
	if err := os.WriteFile(filepath.Join("..", boards.GeneratedPath), out, 0o644); err != nil {
		log.Fatal(err)
	}
}
