package main

// ===========================================================================================================
// async / await (F12). See docs/DESIGN.md "Generators".
//
// `async def` is a def flagged Coroutine (and Generator: its body is a resumable frame, src/gen.odin). Calling it returns a coroutine object;
// with a `yield` in the body it returns an async generator object (flag Async_Gen). `await x` is the hidden call `__canopy_await(x)`, which
// the emitter lowers like `yield from` over rt_await_iter(x): the coroutine awaited, or the iterator that x.__await__() returns, is driven
// by the frame, and the value of the expression is its return value. canopy has no event loop: whoever has one drives the outermost
// coroutine with send() / throw() / close() (docs/GAPS.md).
//
//   async with M as t: BODY      the statements of p_with_stmts (src/withstmt.odin) with `await m.__aenter__()` and `await m.__aexit__(...)`
//   async for t in X: BODY       it = aiter(X); go = True
//   else: ELSE                   while go:
//                                    try: v = await anext(it)
//                                    except StopAsyncIteration: go = False
//                                    if go: t = v; BODY             (break / continue / else behave as for a `while`)
//                                else: ELSE
// ===========================================================================================================

@(thread_local) p_in_async: bool // inside the body of an `async def`
@(thread_local) p_async_def: bool // the next def parsed is an `async def`
@(thread_local) p_comp_await_depth: int // > 0 while parsing inside a potential comprehension/genexp head or body
@(thread_local) p_bad_await_pos: u32 // deferred invalid `await` / async-comp pos while p_comp_await_depth > 0
@(thread_local) p_bad_await_is_comp: bool // true -> "asynchronous comprehension outside of an asynchronous function"
@(thread_local) p_await_count: int // monotonic count of awaits and async comprehensions in the current expression

Comp_Head_Save :: struct {
	depth:       int,
	bad_pos:     u32,
	bad_is_comp: bool,
	await_cnt:   int,
}

// Record an `await` (is_comp=false) or an async list/set/dict comprehension (is_comp=true).
p_note_await :: proc(pos: u32, is_comp: bool) {
	p_await_count += 1
	if p_in_async {
		p_gen_nested = true
		return
	}
	if p_comp_await_depth > 0 {
		if p_bad_await_pos == 0 {
			p_bad_await_pos = pos
			p_bad_await_is_comp = is_comp
		}
		return
	}
	if is_comp {
		p_fail(pos, "asynchronous comprehension outside of an asynchronous function")
	}
	p_fail(pos, "'await' outside async function")
}

p_comp_head_enter :: proc() -> Comp_Head_Save {
	s := Comp_Head_Save{
		depth       = p_comp_await_depth,
		bad_pos     = p_bad_await_pos,
		bad_is_comp = p_bad_await_is_comp,
		await_cnt   = p_await_count,
	}
	p_comp_await_depth += 1
	p_bad_await_pos = 0
	p_bad_await_is_comp = false
	return s
}

p_comp_head_leave_not_comp :: proc(s: Comp_Head_Save) {
	my_pos := p_bad_await_pos
	my_comp := p_bad_await_is_comp
	p_comp_await_depth = s.depth
	p_bad_await_pos = s.bad_pos
	p_bad_await_is_comp = s.bad_is_comp
	if my_pos != 0 {
		if p_comp_await_depth > 0 {
			if p_bad_await_pos == 0 {
				p_bad_await_pos = my_pos
				p_bad_await_is_comp = my_comp
			}
		} else if my_comp {
			p_fail(my_pos, "asynchronous comprehension outside of an asynchronous function")
		} else {
			p_fail(my_pos, "'await' outside async function")
		}
	}
}

// Desugar `async for target in iter: body` into statements. When `already_aiter` is true, `iter` is already
// the result of `__canopy_aiter(...)` (used for the outermost async clause of a hoisted comprehension/genexp).
p_make_async_for_stmts :: proc(pos: u32, target: u32, iter: u32, body: u32, already_aiter: bool) -> u32 {
	stmts := make([dynamic]u32, 0, 3, context.temp_allocator)
	it_expr: u32
	if already_aiter {
		it_expr = iter
	} else {
		it := p_hidden_id()
		append(&stmts, p_assign_node(pos, p_mk(.Name, pos, it), cv_call(pos, "__canopy_aiter", iter)))
		it_expr = p_mk(.Name, pos, it)
	}
	go := p_hidden_id()
	v := p_hidden_id()
	append(&stmts, p_assign_node(pos, p_mk(.Name, pos, go), p_mk(.Bool_Lit, pos, 1)))
	next := cv_call(pos, "__canopy_await", cv_call(pos, "__canopy_anext", it_expr))
	fetch := make([dynamic]u32, 0, 1, context.temp_allocator)
	append(&fetch, p_assign_node(pos, p_mk(.Name, pos, v), next))
	stop := make([dynamic]u32, 0, 1, context.temp_allocator)
	append(&stop, p_assign_node(pos, p_mk(.Name, pos, go), p_mk(.Bool_Lit, pos, 0)))
	handler := p_mk(.Except_Handler, pos, p_mk(.Name, pos, intern("StopAsyncIteration")), 0, list_add(stop[:]))
	try_node := node_add(Node{kind = .Try, pos = pos, a = list_add(fetch[:]), b = list_add([]u32{handler}), c = 0, d = 0})
	run := make([dynamic]u32, 0, 4, context.temp_allocator)
	append(&run, p_assign_node(pos, target, p_mk(.Name, pos, v)))
	append(&run, ..list_get(body))
	guard := p_mk(.If, pos, p_mk(.Name, pos, go), list_add(run[:]), 0)
	loop := p_mk(.While, pos, p_mk(.Name, pos, go), list_add([]u32{try_node, guard}))
	append(&stmts, loop)
	return list_add(stmts[:])
}

// `async def`, `async for`, `async with` (the current token is `async`).
p_parse_async :: proc(out: ^[dynamic]u32) {
	pos := p_pos()
	if p_tok_kind(p_tok + 1) != .Name {
		p_fail(pos, "'async' must be followed by def, for or with")
	}
	switch p_tok_text(p_tok + 1) {
	case "def":
		p_advance()
		p_async_def = true
		p_emit_def(out, p_parse_def())
	case "with":
		if !p_in_async {
			p_fail(pos, "'async with' outside async function")
		}
		p_advance()
		p_with_async = true
		p_gen_nested = true
		p_parse_with(out)
	case "for":
		if !p_in_async {
			p_fail(pos, "'async for' outside async function")
		}
		p_advance()
		p_gen_nested = true
		p_parse_async_for(out)
	case:
		p_fail(pos, "'async' must be followed by def, for or with")
	}
}

p_parse_async_for :: proc(out: ^[dynamic]u32) {
	pos := p_pos()
	p_advance() // for
	tpos := p_pos()
	target := p_parse_for_target()
	seq_target := p_is_target_seq(target)
	if seq_target {
		p_check_target(target)
	} else if nodes[target].kind != .Name {
		p_fail(tpos, "the target of a for loop must be a plain name")
	}
	if !p_is_kw(.In) {
		p_fail(p_pos(), "expected 'in'")
	}
	p_advance()
	iter := p_parse_exprs()
	p_loops += 1
	base := len(p_breaks)
	body := p_parse_suite("'async for' statement", pos)
	p_loops -= 1
	it := p_hidden_id()
	go := p_hidden_id()
	v := p_hidden_id()
	append(out, p_assign_node(pos, p_mk(.Name, pos, it), cv_call(pos, "__canopy_aiter", iter)))
	append(out, p_assign_node(pos, p_mk(.Name, pos, go), p_mk(.Bool_Lit, pos, 1)))
	next := cv_call(pos, "__canopy_await", cv_call(pos, "__canopy_anext", p_mk(.Name, pos, it)))
	fetch := make([dynamic]u32, 0, 1, context.temp_allocator)
	append(&fetch, p_assign_node(pos, p_mk(.Name, pos, v), next))
	stop := make([dynamic]u32, 0, 1, context.temp_allocator)
	append(&stop, p_assign_node(pos, p_mk(.Name, pos, go), p_mk(.Bool_Lit, pos, 0)))
	handler := p_mk(.Except_Handler, pos, p_mk(.Name, pos, intern("StopAsyncIteration")), 0, list_add(stop[:]))
	try_node := node_add(Node{kind = .Try, pos = pos, a = list_add(fetch[:]), b = list_add([]u32{handler}), c = 0, d = 0})
	run := make([dynamic]u32, 0, 4, context.temp_allocator)
	p_assign_value(target, p_mk(.Name, tpos, v), &run)
	append(&run, ..list_get(body))
	guard := p_mk(.If, pos, p_mk(.Name, pos, go), list_add(run[:]), 0)
	loop := p_mk(.While, pos, p_mk(.Name, pos, go), list_add([]u32{try_node, guard}))
	p_finish_loop(out, loop, base)
}
