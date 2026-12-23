package gen_test

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"sync"
	"testing"

	"github.com/kbirk/scg/internal/gen/cpp_gen"
	"github.com/kbirk/scg/internal/gen/go_gen"
	"github.com/kbirk/scg/internal/parse"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

// The examples in README.md must compile against code generated from the schemas
// shown there. An example is either a whole file, declarations, or statements;
// the latter are put into a function whose parameters are the things examples
// take for granted, such as a connected client.

type readmeExample struct {
	line int
	lang string // "" for a schema
	code string
}

func readmeExamples(t *testing.T) []readmeExample {
	t.Helper()
	content, err := os.ReadFile(filepath.Join(repoRoot, "README.md"))
	require.NoError(t, err)
	var out []readmeExample
	var current *readmeExample
	for i, line := range strings.Split(string(content), "\n") {
		if lang, ok := strings.CutPrefix(line, "```"); ok {
			if current == nil {
				current = &readmeExample{line: i + 1, lang: lang}
			} else {
				out = append(out, *current)
				current = nil
			}
			continue
		}
		if current != nil {
			current.code += line + "\n"
		}
	}
	require.Nil(t, current, "README.md: a code block is not closed")
	return out
}

func examplesIn(t *testing.T, lang string, atLeast int) []readmeExample {
	t.Helper()
	var out []readmeExample
	for _, e := range readmeExamples(t) {
		if e.lang == lang {
			out = append(out, e)
		}
	}
	require.GreaterOrEqual(t, len(out), atLeast, "examples not found; has the format of README.md changed?")
	return out
}

// readmeSchema parses the schemas shown in the README as one file.
func readmeSchema(t *testing.T) *parse.Parse {
	t.Helper()
	var schema string
	for _, e := range examplesIn(t, "", 3) {
		schema += e.code
	}
	dir := t.TempDir()
	require.NoError(t, os.MkdirAll(filepath.Join(dir, "pingpong"), 0755))
	require.NoError(t, os.WriteFile(filepath.Join(dir, "pingpong", "pingpong.scg"), []byte(schema), 0644))
	p, err := parse.NewParse(dir)
	require.NoError(t, err)
	return p
}

var goImports = map[string]string{
	"context":  "context",
	"fmt":      "fmt",
	"io":       "io",
	"log":      "log",
	"rpc":      "github.com/kbirk/scg/pkg/rpc",
	"pingpong": "github.com/yourname/repo/pingpong",
}

var (
	goImportBlock = regexp.MustCompile(`(?s)^import \(.*?\n\)\n`)
	goDefinition  = regexp.MustCompile(`(?m)^(\w+(?:, \w+)*) := `)
	goComment     = regexp.MustCompile(`//.*`)
)

// goExampleFile completes an example to a Go file. An example that shows its
// imports must show all of them.
func goExampleFile(code string) string {
	if strings.HasPrefix(code, "package ") {
		return code
	}
	imports := goImportBlock.FindString(code)
	body := strings.TrimPrefix(code, imports)
	if !regexp.MustCompile(`(?m)^(func|type) `).MatchString(body) {
		// An example may leave a result unused.
		for _, m := range goDefinition.FindAllStringSubmatch(body, -1) {
			for _, name := range strings.Split(m[1], ", ") {
				body += "_ = " + name + "\n"
			}
		}
		body = "func example(ctx context.Context, client *rpc.Client, server *rpc.Server) {\n{\n" + body + "}\n}\n"
	}
	var add []string
	for name, path := range goImports {
		used := regexp.MustCompile(`\b` + name + `\.`).MatchString(goComment.ReplaceAllString(body, ""))
		if used && !strings.Contains(imports, fmt.Sprintf("%q", path)) && (imports == "" || name == "rpc" || name == "context") {
			add = append(add, fmt.Sprintf("import %q\n", path))
		}
	}
	sort.Strings(add)
	return "package example\n\n" + strings.Join(add, "") + imports + body
}

func TestReadmeGoExamplesCompile(t *testing.T) {
	const module = "github.com/yourname/repo"
	examples := examplesIn(t, "go", 10)
	dir := goModule(t, module)
	require.NoError(t, go_gen.GenerateGoCode(module, dir, readmeSchema(t)))
	generated, err := os.ReadFile(filepath.Join(dir, "pingpong", "pingpong.go"))
	require.NoError(t, err)
	for _, e := range examples {
		if strings.Contains(string(generated), e.code) {
			continue // an excerpt from generated code
		}
		pkg := filepath.Join(dir, fmt.Sprintf("readme_line_%d", e.line))
		require.NoError(t, os.MkdirAll(pkg, 0755))
		require.NoError(t, os.WriteFile(filepath.Join(pkg, "example.go"), []byte(goExampleFile(e.code)), 0644))
	}
	runGo(t, dir, "mod", "tidy")
	runGo(t, dir, "vet", "./...")
}

const cppExamplePreamble = `
#include "scg/client.h"
#include "scg/macro.h"
#include "scg/server.h"
#include "pingpong/pingpong.h"
#include <cstdio>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
namespace glm { struct vec2 { float x = 0; float y = 0; }; }
template <typename T> void handle(const T&) {}
void runCheckpoint(pingpong::PingPongApi& api);
`

var cppInclude = regexp.MustCompile(`(?m)^#include .*\n`)

// cppExampleFile completes an example to a C++ file.
func cppExampleFile(code string) string {
	if strings.Contains(code, "int main()") {
		return code
	}
	includes := strings.Join(cppInclude.FindAllString(code, -1), "")
	body := cppInclude.ReplaceAllString(code, "")
	if !regexp.MustCompile(`(?m)^(struct|class|namespace|void) `).MatchString(body) {
		body = "void example(std::shared_ptr<scg::rpc::Client> client, std::shared_ptr<scg::rpc::Server> server, scg::rpc::ServerConfig config, pingpong::ChatMessage ev) {\n{\n" + body + "}\n}\n"
	}
	return includes + cppExamplePreamble + body
}

func TestReadmeCppExamplesCompile(t *testing.T) {
	cxx, includes := cppCompiler(t)
	examples := examplesIn(t, "cpp", 12)
	out := t.TempDir()
	require.NoError(t, cpp_gen.GenerateCppCode("", out, readmeSchema(t)))
	args := append([]string{"-std=c++17", "-fsyntax-only", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-variable",
		"-Wno-unused-but-set-variable", "-DASIO_STANDALONE", "-I" + out}, includes...)
	args = append(args, "-x", "c++", "-")

	sem := make(chan struct{}, min(runtime.NumCPU(), 6)) // the WebSocket headers take a lot of memory
	var wg sync.WaitGroup
	for _, e := range examples {
		wg.Add(1)
		go func() {
			defer wg.Done()
			sem <- struct{}{}
			defer func() { <-sem }()
			cmd := exec.Command(cxx, args...)
			cmd.Stdin = bytes.NewReader([]byte(cppExampleFile(e.code)))
			msg, err := cmd.CombinedOutput()
			assert.NoError(t, err, "README.md:%d does not compile:\n%s", e.line, firstLines(string(msg), 15))
		}()
	}
	wg.Wait()
}
