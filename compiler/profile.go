package compiler

import (
	"go/ast"
	"go/token"
	"go/types"
)

// profileBool recognizes only a direct, side-effect-free image-profile
// intrinsic (or its negation). Ordinary conditions keep their usual codegen;
// stored boolean results still evaluate correctly but do not prune branches.
func profileBool(p *Program, e ast.Expr, wide bool) (bool, bool) {
	switch e := ast.Unparen(e).(type) {
	case *ast.UnaryExpr:
		if e.Op == token.NOT {
			v, ok := profileBool(p, e.X, wide)
			return !v, ok
		}
	case *ast.CallExpr:
		if len(e.Args) != 0 || e.Ellipsis.IsValid() {
			return false, false
		}
		var id *ast.Ident
		switch fun := ast.Unparen(e.Fun).(type) {
		case *ast.SelectorExpr:
			id = fun.Sel
		case *ast.Ident:
			id = fun
		}
		fn, _ := p.Info.Uses[id].(*types.Func)
		if p.stubName(fn) == "sys.WideIdentity" {
			return wide, true
		}
	}
	return false, false
}

// inspectProfile follows the same profile branches as codegen, including an
// if initializer's side effects. It never mutates the shared Program: callers
// may compile the same parsed program with both profiles, in either order.
func inspectProfile(p *Program, root ast.Node, wide bool, visit func(ast.Node) bool) {
	if root == nil {
		return
	}
	ast.Inspect(root, func(n ast.Node) bool {
		if !visit(n) {
			return false
		}
		if stmt, ok := n.(*ast.IfStmt); ok {
			if value, known := profileBool(p, stmt.Cond, wide); known {
				inspectProfile(p, stmt.Init, wide, visit)
				inspectProfile(p, stmt.Cond, wide, visit)
				if value {
					inspectProfile(p, stmt.Body, wide, visit)
				} else {
					inspectProfile(p, stmt.Else, wide, visit)
				}
				return false
			}
		}
		return true
	})
}
