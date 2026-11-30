package compiler

import (
	"fmt"
	"go/ast"
	"go/token"
	"go/types"
)

// closure is a func literal compiled as a hidden function whose parameters
// are the variables it captures.
type closure struct {
	info     *funcInfo
	lit      *ast.FuncLit
	captures []*types.Var
}

// nameLits names every func literal <pkg>.<enclosing>.func<N> (main
// included: main.main.func1; <pkg> is pkgPrefix), N counting from 1 in source order within
// each top-level function (nested literals included).
func (g *gen) nameLits(decls []*ast.FuncDecl) {
	g.litNames = map[*ast.FuncLit]string{}
	for _, fd := range decls {
		pkg := pkgPrefix(g.p.Info.Defs[fd.Name].Pkg())
		n := 0
		ast.Inspect(fd.Body, func(node ast.Node) bool {
			if lit, ok := node.(*ast.FuncLit); ok {
				n++
				g.litNames[lit] = fmt.Sprintf("%s.%s.func%d", pkg, funcName(g.p.Info.Defs[fd.Name].(*types.Func)), n)
			}
			return true
		})
	}
}

// actorBuiltins maps each builtin function (by stubName: gogo/actor and
// gogo/port) to its BUILTIN id. The arguments go into consecutive
// registers; the two-result builtins (ReceiveTimeout, call, Whereis,
// port.Open, sys.Config) write dst and dst+1, so they are only compiled by assign,
// which passes two fresh temporaries.
var actorBuiltins = map[string]uint32{
	"Spawn": BSpawn, "SpawnLink": BSpawnLink, "SpawnOpt": BSpawnOpt,
	"Self": BSelf, "Send": BSend, "Receive": BReceive,
	"Link": BLink, "Unlink": BUnlink, "TrapExit": BTrapExit, "Exit": BExit,
	"Kill": BKill, "Monitor": BMonitor, "Demonitor": BDemonitor,
	"MakeRef": BMakeRef, "ReceiveTimeout": BReceiveTimeout,
	"SendAfter": BSendAfter, "CancelTimer": BCancelTimer, "Sleep": BSleep,
	"Now": BNow, "Limit": BLimit, "call": BCallErr, "Reply": BReply, "register": BRegisterErr,
	"Whereis": BWhereis, "Unregister": BUnregister,
	"port.open": BPortOpen, "port.Close": BPortClose, "port.Handoff": BPortHandoff,
	"net.Subscribe": BNetSubscribe, "sys.Config": BConfigGet,
	"sys.Time": BUnixTime, "sys.SetTime": BSetUnixTime, "sys.Random": BRandom,
	"bytes.NewBuffer": BBufNew, "bytes.FromString": BBytesFrom, "bytes.FromSlice": BBytesFrom,
	"maps.compare": BCmp, "maps.equal": BCmp, "fmt.sprint": BSprint,
}

// bytesMethods maps each gogo/bytes method (by bytesMethod) to its
// BUILTIN id; the receiver is its first argument.
var bytesMethods = map[string]uint32{
	"Buffer.WriteString": BBufWrite, "Buffer.Write": BBufWrite, "Buffer.WriteByte": BBufWrite,
	"Buffer.WriteBytes": BBufWrite, "Buffer.Len": BLen, "Buffer.Freeze": BBufFreeze,
	"Bytes.Len": BLen, "Bytes.At": BIndex, "Bytes.Slice": BSlice, "Bytes.String": BStrFrom,
	"Bytes.Equal": BBytesEqual, "Bytes.CopyTo": BBytesCopyto,
}

// bytesMethodCall compiles x.M(args) of a gogo/bytes method (name as
// bytesMethod gives it) into dst: BUILTIN with x and the arguments in
// consecutive registers.
func (f *fn) bytesMethodCall(call *ast.CallExpr, sel *ast.SelectorExpr, name string, dst uint8) {
	id, ok := bytesMethods[name]
	if !ok {
		f.fail(call, "internal error: unexpected method %s", name)
	}
	mark := f.next
	recv := f.alloc(sel.X)
	f.exprInto(sel.X, recv)
	_, n := f.args(call) // right above recv
	f.asm.EmitExt(OpBuiltin, dst, recv, n+1, id)
	f.next = mark
}

// actorCall compiles a call of the builtin function called name (stubName)
// into dst.
func (f *fn) actorCall(call *ast.CallExpr, name string, dst uint8) {
	switch name {
	case "sys.WideIdentity":
		value := uint32(TermFalse)
		if f.g.wideIdentity {
			value = TermTrue
		}
		f.asm.EmitExt(OpLoadk, dst, 0, 0, value)
	case "Info": // ProcInfo{Memory: MEMORY(p)}
		st := structType(f.g.p.Info.TypeOf(call))
		if st == nil {
			f.fail(call, "internal error: actor.Info result is not a struct")
		}
		idx, ok := f.g.typeIndex(st)
		if !ok {
			f.fail(call, "internal error: ProcInfo has no type index")
		}
		base, n := f.args(call)
		f.asm.EmitExt(OpBuiltin, base, base, n, BMemory)
		f.asm.EmitExt(OpNewstruct, dst, base, 1, idx)
	case "sys.Args":
		f.sysArgs(call, dst)
	default:
		id, ok := actorBuiltins[name]
		if !ok {
			f.fail(call, "internal error: unexpected builtin function %s", name)
		}
		if twoResult[name] {
			f.fail(call, "internal error: %s outside a two-value assignment", name)
		}
		var base, n uint8
		if name == "SendAfter" {
			base, n = f.sendAfterArgs(call)
		} else {
			base, n = f.args(call)
		}
		f.asm.EmitExt(OpBuiltin, dst, base, n, id)
	}
}

// discardedActorCall compiles e if it is a call of actor.Call or
// actor.Register whose results are discarded (an expression statement):
// the builtin under it, B_CALL_ERR or B_REGISTER_ERR, without the library
// function that turns its code into an error, so a program that ignores
// the error does not carry that function or errors.Code's reserved type
// row (and the rows before it). It reports whether it did.
func (f *fn) discardedActorCall(e ast.Expr) bool {
	call, ok := ast.Unparen(e).(*ast.CallExpr)
	if !ok || call.Ellipsis.IsValid() {
		return false
	}
	sel, ok := ast.Unparen(call.Fun).(*ast.SelectorExpr)
	if !ok {
		return false
	}
	fn, _ := f.g.p.Info.Uses[sel.Sel].(*types.Func)
	if fn == nil || fn.Pkg() == nil || fn.Pkg().Path() != ActorPath {
		return false
	}
	var id uint32
	results := 1
	switch fn.Name() {
	case "Call":
		id, results = BCallErr, 2
	case "Register":
		id = BRegisterErr
	default:
		return false
	}
	if len(call.Args) != fn.Type().(*types.Signature).Params().Len() {
		return false // Call(g()): the library function takes it
	}
	dst := f.allocN(call, results)
	base, n := f.args(call)
	f.asm.EmitExt(OpBuiltin, dst, base, n, id)
	return true
}

// sendAfterArgs puts the arguments of actor.SendAfter(to, msg, ms) into
// consecutive registers in B_SEND_AFTER's order, ms, to, msg (the order
// of the gogo/actor API before v0.2.0, which the builtin keeps). They are
// evaluated in that order too, ms first, which compiles a call written in
// the old order to the same code, unless that could differ from Go's
// left-to-right order: when ms may call a function and to or msg is not
// stable (a function it calls could change what to or msg reads), they
// are evaluated left to right.
func (f *fn) sendAfterArgs(call *ast.CallExpr) (base uint8, n uint8) {
	sig := f.g.p.Info.TypeOf(call.Fun).(*types.Signature)
	if len(call.Args) == 1 { // SendAfter(g()): g's results, moved into place
		t := f.allocN(call, 3)
		f.multiCallInto(call.Args[0], t, tupleTypes(sig.Params()))
		base = f.allocN(call, 3)
		f.asm.Emit(OpMove, base, t+2, 0)
		f.asm.Emit(OpMove, base+1, t, 0)
		f.asm.Emit(OpMove, base+2, t+1, 0)
		return base, 3
	}
	to, msg, ms := call.Args[0], call.Args[1], call.Args[2]
	base = uint8(f.next)
	for _, a := range []ast.Expr{ms, to, msg} {
		f.allocFor(a)
	}
	order := []int{2, 0, 1} // argument indexes, evaluated in this order
	if !f.stable(ms) && (!f.stable(to) || !f.stable(msg)) {
		order = []int{0, 1, 2}
	}
	reg := [3]uint8{base + 1, base + 2, base} // argument index -> register
	for _, i := range order {
		f.valueInto(call.Args[i], sig.Params().At(i).Type(), reg[i])
	}
	return base, 3
}

// stable reports whether e's value cannot depend on when it is evaluated
// among other expressions: e calls no function (conversions and
// actor.Self() aside) and reads nothing a call could change, only
// constants, package-level variables (read-only), local variables that
// do not live in a box, and literals and field selections of those.
func (f *fn) stable(e ast.Expr) bool {
	ok := true
	ast.Inspect(e, func(n ast.Node) bool {
		if !ok {
			return false
		}
		switch x := n.(type) {
		case nil, *ast.BasicLit, *ast.CompositeLit, *ast.KeyValueExpr, *ast.ParenExpr, *ast.BinaryExpr:
		case *ast.UnaryExpr:
			ok = x.Op != token.AND && x.Op != token.ARROW
		case *ast.Ident:
			if v, isVar := f.g.p.Info.ObjectOf(x).(*types.Var); isVar && !v.IsField() && globalVar(f.g.p.Info, x) == nil {
				_, boxed := f.isBoxedVar(x)
				ok = !boxed
			}
		case *ast.SelectorExpr: // a field of a value (not through a pointer), or pkg.Name
			if s := f.g.p.Info.Selections[x]; s != nil && (s.Kind() != types.FieldVal || isPointer(f.g.p.Info.TypeOf(x.X))) {
				ok = false
			}
		case *ast.CallExpr:
			ok = f.g.p.Info.Types[x.Fun].IsType() || f.stubOf(x) == "Self"
		default:
			ok = false
		}
		return ok
	})
	return ok
}

// twoResultCall compiles a two-result builtin call (ReceiveTimeout, call,
// Whereis, port.Open, sys.Config and the gogo/fs ones) whose results go to dst and dst+1, two fresh
// temporaries.
func (f *fn) twoResultCall(call *ast.CallExpr, dst uint8) {
	name := f.stubOf(call)
	if !twoResult[name] {
		f.fail(call, "internal error: two-value assignment from something other than a two-result builtin")
	}
	if _, isFs := fsOps[name]; isFs {
		f.fsCall(call, name, dst)
		return
	}
	if _, isCode := codeOps[name]; isCode {
		f.codeCall(call, name, dst)
		return
	}
	if _, isFloat := floatOps[name]; isFloat {
		f.floatCall(call, name, dst)
		return
	}
	mark := f.next
	base, n := f.args(call)
	f.asm.EmitExt(OpBuiltin, dst, base, n, actorBuiltins[name])
	f.next = mark
}

// closureInto compiles func literal lit into dst: the captured variables
// go into consecutive registers and MKCLOSURE packs them with the hidden
// function, whose leading parameters they become (its own parameters
// follow; see OP_CALLV).
func (f *fn) closureInto(lit *ast.FuncLit, dst uint8) {
	caps := litCaptures(f.g.p.Info, lit)
	if len(caps)+len(f.g.declParams(lit.Type)) > maxRegs {
		f.fail(lit, "closure captures too many variables")
	}
	info := &funcInfo{name: f.g.litNames[lit]}
	idx := uint32(len(f.g.funcs))
	f.g.funcs = append(f.g.funcs, info)
	f.g.pending = append(f.g.pending, closure{info, lit, caps})

	mark := f.next
	base := f.allocN(lit, len(caps))
	for i, v := range caps {
		r, ok := f.locals[v]
		if !ok {
			f.fail(lit, "internal error: captured variable %s has no register", v.Name())
		}
		f.asm.Emit(OpMove, base+uint8(i), r, 0)
	}
	f.asm.EmitExt(OpMkclosure, dst, base, uint8(len(caps)), idx)
	f.next = mark
}

// funcValueInto compiles the top-level function fn (of any signature) used
// as a value into dst: a closure without captures.
func (f *fn) funcValueInto(n ast.Node, fn *types.Func, dst uint8) {
	idx, ok := f.g.funcIndex(fn)
	if !ok {
		f.fail(n, "internal error: unknown function %s", fn.Name())
	}
	f.asm.EmitExt(OpMkclosure, dst, 0, 0, idx)
}

// methodIdx returns the function index of method m (declared in a
// compiled package, so indexed by Compile).
func (f *fn) methodIdx(n ast.Node, m *types.Func) uint32 {
	idx, ok := f.g.methodFunc(m)
	if !ok {
		f.fail(n, "internal error: unknown method %s", funcName(m))
	}
	return idx
}

// methodCall compiles a call of method m into dst. A method is a function
// whose parameter 0 is the receiver: x.M(args) passes x in the register
// right below the arguments (a variadic method's slice is built above
// it, as for a function), and T.M(x, args), a method expression, is a
// plain call of that function.
func (f *fn) methodCall(call *ast.CallExpr, sel *ast.SelectorExpr, m *types.Func, dst uint8) {
	idx := f.methodIndex(sel, m)
	mark := f.next
	defer func() { f.next = mark }()
	if f.g.p.Info.Selections[sel].Kind() == types.MethodExpr {
		base, n := f.args(call)
		f.asm.EmitExt(OpCall, dst, base, n, idx)
		return
	}
	recv := f.receiver(sel)
	base, n := f.args(call) // right above recv
	if n > 0 && base != recv+1 {
		f.fail(call, "internal error: call arguments not above the receiver")
	}
	if int(n)+1 > maxRegs {
		f.fail(call, "too many arguments")
	}
	f.asm.EmitExt(OpCall, dst, recv, n+1, idx)
}

// receiver evaluates the receiver of x.M into a fresh register (for a
// method promoted from an embedded field, that field of x). A value
// receiver gets x's value: structs are immutable, so the method cannot
// change the caller's copy.
func (f *fn) receiver(sel *ast.SelectorExpr) uint8 {
	s := f.g.p.Info.Selections[sel]
	recv := f.allocFor(sel.X)
	if isIface(s.Recv()) { // an interface's method set is flat: no field path
		f.exprInto(sel.X, recv)
		return recv
	}
	idx := s.Index()
	path := idx[:len(idx)-1] // a promoted method: its embedded receiver
	xt := f.g.p.Info.TypeOf(sel.X)
	m := s.Obj().(*types.Func)
	switch ptrRecv := isPointer(m.Type().(*types.Signature).Recv().Type()); {
	case ptrRecv && !isPointer(xt): // x.M() of a pointer method: &x, x's box
		if _, ok := f.isBoxedVar(sel.X); !ok || len(path) > 0 {
			f.fail(sel, "internal error: pointer method on a value without a box")
		}
		f.asm.Emit(OpMove, recv, f.localOf(sel.X), 0)
	case isPointer(xt) && !ptrRecv && len(path) == 0: // p.M() of a value method: a copy of *p
		mark := f.next
		p := f.operand(sel.X)
		f.derefInto(sel, pointerOf(xt), p, recv)
		f.next = mark
	default: // the pointer itself (a pointer method), or the value; down the
		// embedded fields, also from a pointer (its target is laid out as
		// the struct)
		f.exprInto(sel.X, recv)
		f.fieldPathInto(sel, path, recv, recv)
	}
	return recv
}

// methodValueInto compiles x.M, a method value, into dst: a closure of
// method m capturing x, which becomes the method's parameter 0 when the
// closure is called (see OP_CALLV). T.M, a method expression, is the
// method's function itself: a closure without captures.
func (f *fn) methodValueInto(sel *ast.SelectorExpr, m *types.Func, dst uint8) {
	idx := f.methodIndex(sel, m)
	if f.g.p.Info.Selections[sel].Kind() == types.MethodExpr {
		f.asm.EmitExt(OpMkclosure, dst, 0, 0, idx)
		return
	}
	mark := f.next
	recv := f.receiver(sel)
	f.asm.EmitExt(OpMkclosure, dst, recv, 1, idx)
	f.next = mark
}

// typeSwitch compiles `switch m := x.(type)` for any expression x of type
// any: x is evaluated once into one register, which m names in every
// clause; each case is a TYPEIS/JMPF test, and default runs when no case
// matched.
func (f *fn) typeSwitch(s *ast.TypeSwitchStmt) {
	label := f.takeLabel()
	var x ast.Expr
	switch a := s.Assign.(type) {
	case *ast.ExprStmt:
		x = a.X.(*ast.TypeAssertExpr).X
	case *ast.AssignStmt:
		x = a.Rhs[0].(*ast.TypeAssertExpr).X
	}
	scope := f.next
	m := f.alloc(s)
	f.exprInto(x, m)

	endL := f.asm.NewLabel()
	f.setLabel(label, endL)
	defer f.dropLabel(label)
	var def *ast.CaseClause
	for _, stmt := range s.Body.List {
		cc := stmt.(*ast.CaseClause)
		if cc.List == nil {
			def = cc
			continue
		}
		bodyL, nextL := f.asm.NewLabel(), f.asm.NewLabel()
		mark := f.next
		t := f.allocScalar(cc) // TYPEIS results are bools
		for i, te := range cc.List {
			if f.g.p.Info.Types[te].IsNil() { // case nil: m == nil
				r := f.allocN(te, 2)
				f.asm.Emit(OpMove, r, m, 0)
				f.asm.EmitExt(OpLoadk, r+1, 0, 0, TermNil)
				f.cmpRegs(te, r, anyType, OpEq, t)
			} else if tt := f.g.p.Info.TypeOf(te); isIface(tt) {
				f.ifaceTest(te, tt, m, t)
			} else {
				f.typeTest(te, m, t)
			}
			if i == len(cc.List)-1 {
				f.jump(OpJmpf, t, nextL)
			} else {
				f.jump(OpJmpt, t, bodyL)
			}
		}
		f.next = mark
		f.bind(bodyL)
		f.caseBody(cc, m, endL)
		f.jump(OpJmp, 0, endL)
		f.bind(nextL)
	}
	if def != nil {
		f.caseBody(def, m, endL)
	}
	f.bindEnd(endL)
	f.next = scope
}

// caseBody compiles a clause with its binder (if any) on register m;
// break leaves the switch. In a clause of one concrete type the binder has
// that type: m is unboxed in place (no later clause tests it).
func (f *fn) caseBody(cc *ast.CaseClause, m uint8, endL Label) {
	if v, ok := f.g.p.Info.Implicits[cc].(*types.Var); ok {
		f.locals[v] = m
		if len(cc.List) == 1 && !isIface(v.Type()) && f.uses(cc.Body, v) {
			f.unbox(cc, v.Type(), m)
		}
		f.boxVar(cc, v, m) // in place: the clauses are exclusive
	}
	f.breakTo = append(f.breakTo, endL)
	f.block(cc.Body)
	f.breakTo = f.breakTo[:len(f.breakTo)-1]
}

// uses reports whether the statements body refer to variable v.
func (f *fn) uses(body []ast.Stmt, v *types.Var) bool {
	found := false
	for _, s := range body {
		ast.Inspect(s, func(n ast.Node) bool {
			if id, ok := n.(*ast.Ident); ok && f.g.p.Info.Uses[id] == v {
				found = true
			}
			return !found
		})
	}
	return found
}

// ArgsKey is the configuration key under which a host serves the program's
// arguments (sys.Args): each argument followed by a NUL byte, so empty
// arguments survive and no arguments is an unset key. A NUL cannot be in
// an argument, and the key cannot be set by `gogo config`.
const ArgsKey = "\x00args"

// sysArgs compiles sys.Args() inline, with no builtin of its own (so no
// VM code and no image minor): it reads ArgsKey with CONFIG_GET and splits
// the value at the NULs into a new []string, as
//
//	s, _ := sys.Config(ArgsKey)
//	a := []string{}
//	for i, start := 0, 0; i < len(s); i++ {
//		if s[i] == 0 { a = append(a, s[start:i]); start = i + 1 }
//	}
func (f *fn) sysArgs(call *ast.CallExpr, dst uint8) {
	mark := f.next
	s := f.allocN(call, 2) // s, ok
	f.seqCall(call, s, BConfigGet, func(r uint8) {
		f.asm.EmitExt(OpLoadk, r, 0, 0, TermConst(f.g.b.AddString(ArgsKey)))
	})
	out := f.alloc(call)
	f.seqCall(call, out, BMakeSlice, f.loadInt(0), f.loadInt(0), f.loadInt(0),
		func(r uint8) { f.asm.EmitExt(OpLoadk, r, 0, 0, TermEmptyStr) })
	n, i, start, one, zero, t := f.allocScalar(call), f.allocScalar(call), f.allocScalar(call),
		f.allocScalar(call), f.allocScalar(call), f.allocScalar(call)
	f.seqCall(call, n, BLen, f.moveFrom(s))
	f.asm.EmitExt(OpLoadk, i, 0, 0, TermInt(0))
	f.asm.EmitExt(OpLoadk, start, 0, 0, TermInt(0))
	f.asm.EmitExt(OpLoadk, one, 0, 0, TermInt(1))
	f.asm.EmitExt(OpLoadk, zero, 0, 0, TermInt(0))
	loop, next, end := f.asm.NewLabel(), f.asm.NewLabel(), f.asm.NewLabel()
	f.bind(loop)
	f.asm.Emit(OpLt, t, i, n)
	f.jump(OpJmpf, t, end)
	f.seqCall(call, t, BIndex, f.moveFrom(s), f.moveFrom(i))
	f.asm.Emit(OpEq, t, t, zero)
	f.jump(OpJmpf, t, next)
	sub := f.alloc(call)
	f.seqCall(call, sub, BSlice, f.moveFrom(s), f.moveFrom(start), f.moveFrom(i))
	f.seqCall(call, out, BAppend, f.moveFrom(out), f.loadInt(AppendTerm),
		func(r uint8) { f.asm.EmitExt(OpLoadk, r, 0, 0, TermEmptyStr) }, f.moveFrom(sub))
	f.asm.Emit(OpAdd, start, i, one)
	f.bind(next)
	f.asm.Emit(OpAdd, i, i, one)
	f.jump(OpJmp, 0, loop)
	f.bindEnd(end)
	f.asm.Emit(OpMove, dst, out, 0)
	f.next = mark
}
