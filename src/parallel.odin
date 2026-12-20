package main

import "base:runtime"
import "core:mem"
import vmem "core:mem/virtual"
import "core:os"
import "core:strconv"
import "core:sync"
import "core:thread"

// Reusable lazy worker thread pool for parallelizing independent compiler stages
// (frontend lexing/parsing, checking, pruning, range analysis, C emission, C splitting,
// and object-cache hashing/I/O).
//
// Design invariants:
//   * Zero overhead on small/single-file builds: background threads and worker arenas are
//     only created on the first parallel dispatch whose item count meets `min_parallel`.
//   * Lock-free memory allocation: every worker `w` owns three private `.Single_Thread`
//     virtual arenas (`persist`, `stage`, `scratch`). Workers never allocate from the main
//     thread's global arenas (`whole_arena`, `token_arena`, `node_arena`, `extra_arena`, `c_arena`).
//   * Dynamic work-stealing via atomic index increments keeps all cores balanced even when
//     individual files, functions, or C modules vary 100x in size.
//   * Main thread participates as worker 0, so only `n_workers - 1` OS threads are spawned.

PAR_MAX_WORKERS :: 64

Par_Alloc_Mode :: enum {
	Persist, // worker `context.allocator` uses `persist_arenas[w]` (lives until `par_pool_shutdown`)
	Stage,   // worker `context.allocator` uses `stage_arenas[w]` (freed by `par_reset_stage`)
}

Par_Task_Proc :: #type proc(worker_id: int, start: int, end: int, user_data: rawptr)

Par_Pool :: struct {
	initialized:    bool,
	n_workers:      int,
	threads:        [PAR_MAX_WORKERS]^thread.Thread,
	persist_arenas: [PAR_MAX_WORKERS]vmem.Arena,
	stage_arenas:   [PAR_MAX_WORKERS]vmem.Arena,
	scratch_arenas: [PAR_MAX_WORKERS]vmem.Arena,

	mu:             sync.Mutex,
	work_cond:      sync.Cond,
	done_cond:      sync.Cond,
	gen:            int,
	active_workers: int,
	shutdown:       bool,

	job_fn:         Par_Task_Proc,
	job_data:       rawptr,
	job_count:      int,
	job_chunk:      int,
	job_alloc_mode: Par_Alloc_Mode,
	job_sync_ro:    bool,
	ro_snap:        Par_Ro_Snapshot,
	job_next:       int,
}

par_pool: Par_Pool
par_cached_cores: int

// Number of logical workers available (including the main thread). Cached on first call.
// Honors positive integer `CANOPY_THREADS` when set.
par_worker_count :: proc() -> int {
	if par_cached_cores == 0 {
		n := os.get_processor_core_count()
		if env, found := os.lookup_env("CANOPY_THREADS", context.temp_allocator); found && env != "" {
			if parsed, ok := strconv.parse_int(env); ok && parsed >= 1 {
				n = parsed
			}
		}
		if n < 1 {
			n = 1
		}
		if n > PAR_MAX_WORKERS {
			n = PAR_MAX_WORKERS
		}
		par_cached_cores = n
	}
	return par_cached_cores
}

par_init_worker_arenas :: proc(w: int) {
	arena_check(vmem.arena_init_growing(&par_pool.persist_arenas[w], 256 * mem.Kilobyte))
	arena_check(vmem.arena_init_growing(&par_pool.stage_arenas[w], 256 * mem.Kilobyte))
	arena_check(vmem.arena_init_growing(&par_pool.scratch_arenas[w], 64 * mem.Kilobyte))
	par_pool.persist_arenas[w].flags += {.Single_Thread}
	par_pool.stage_arenas[w].flags += {.Single_Thread}
	par_pool.scratch_arenas[w].flags += {.Single_Thread}
}

par_persist_allocator :: proc(worker_id: int) -> mem.Allocator {
	if par_pool.initialized {
		return vmem.arena_allocator(&par_pool.persist_arenas[worker_id])
	}
	return vmem.arena_allocator(&whole_arena)
}

par_worker_run_chunks :: proc(w: int) {
	fn := par_pool.job_fn
	data := par_pool.job_data
	count := par_pool.job_count
	chunk := par_pool.job_chunk
	mode := par_pool.job_alloc_mode

	saved_alloc := context.allocator
	saved_temp := context.temp_allocator
	defer {
		context.allocator = saved_alloc
		context.temp_allocator = saved_temp
	}

	if mode == .Persist {
		context.allocator = vmem.arena_allocator(&par_pool.persist_arenas[w])
	} else {
		context.allocator = vmem.arena_allocator(&par_pool.stage_arenas[w])
	}
	context.temp_allocator = vmem.arena_allocator(&par_pool.scratch_arenas[w])
	if w > 0 && par_pool.job_sync_ro {
		par_apply_ro_snap(&par_pool.ro_snap)
	}

	for {
		start := sync.atomic_add(&par_pool.job_next, chunk)
		if start >= count {
			break
		}
		end := min(start + chunk, count)
		fn(w, start, end, data)
		vmem.arena_free_all(&par_pool.scratch_arenas[w])
	}
}

par_worker_entry :: proc(t: ^thread.Thread) {
	w := t.user_index
	my_gen := 0
	for {
		sync.mutex_lock(&par_pool.mu)
		for par_pool.gen == my_gen && !par_pool.shutdown {
			sync.cond_wait(&par_pool.work_cond, &par_pool.mu)
		}
		if par_pool.shutdown {
			sync.mutex_unlock(&par_pool.mu)
			return
		}
		my_gen = par_pool.gen
		sync.mutex_unlock(&par_pool.mu)

		par_worker_run_chunks(w)

		sync.mutex_lock(&par_pool.mu)
		par_pool.active_workers -= 1
		if par_pool.active_workers == 0 {
			sync.cond_signal(&par_pool.done_cond)
		}
		sync.mutex_unlock(&par_pool.mu)
	}
}

par_pool_ensure :: proc() {
	if par_pool.initialized {
		return
	}
	n := par_worker_count()
	par_pool.n_workers = n
	for w in 0 ..< n {
		par_init_worker_arenas(w)
	}
	saved_alloc := context.allocator
	context.allocator = runtime.heap_allocator()
	for w in 1 ..< n {
		t := thread.create(par_worker_entry)
		t.user_index = w
		init_ctx := runtime.default_context()
		init_ctx.allocator = vmem.arena_allocator(&par_pool.persist_arenas[w])
		init_ctx.temp_allocator = vmem.arena_allocator(&par_pool.scratch_arenas[w])
		t.init_context = init_ctx
		par_pool.threads[w] = t
		thread.start(t)
	}
	context.allocator = saved_alloc
	par_pool.initialized = true
}

// Run `fn(worker_id, start, end, user_data)` over `0 ..< count`.
// When `count < min_parallel` or only 1 core is available, runs directly on the main thread
// without starting the pool.
par_for :: proc(
	count: int,
	min_parallel: int,
	chunk: int,
	alloc_mode: Par_Alloc_Mode,
	user_data: rawptr,
	fn: Par_Task_Proc,
	sync_ro := true,
) {
	if count <= 0 {
		return
	}
	eff_chunk := max(1, chunk)
	if count < min_parallel || par_worker_count() <= 1 {
		fn(0, 0, count, user_data)
		return
	}
	par_pool_ensure()

	sync.mutex_lock(&par_pool.mu)
	par_pool.job_fn = fn
	par_pool.job_data = rawptr(uintptr(user_data))
	par_pool.job_count = count
	par_pool.job_chunk = eff_chunk
	par_pool.job_alloc_mode = alloc_mode
	par_pool.job_sync_ro = sync_ro
	if sync_ro {
		par_pool.ro_snap = par_capture_ro_snap()
	}
	sync.atomic_store(&par_pool.job_next, 0)
	par_pool.active_workers = par_pool.n_workers - 1
	par_pool.gen += 1
	sync.cond_broadcast(&par_pool.work_cond)
	sync.mutex_unlock(&par_pool.mu)

	par_worker_run_chunks(0)

	sync.mutex_lock(&par_pool.mu)
	for par_pool.active_workers > 0 {
		sync.cond_wait(&par_pool.done_cond, &par_pool.mu)
	}
	par_pool.job_data = nil
	sync.mutex_unlock(&par_pool.mu)
}

// Reset all per-worker stage arenas after the main thread has merged a `.Stage` wave's results.
par_reset_stage :: proc() {
	if !par_pool.initialized {
		return
	}
	for w in 0 ..< par_pool.n_workers {
		vmem.arena_free_all(&par_pool.stage_arenas[w])
	}
}

// Cleanly shut down background worker threads (no-op if the pool was never started).
par_pool_shutdown :: proc() {
	fe_destroy_worker_arenas()
	if !par_pool.initialized {
		return
	}
	sync.mutex_lock(&par_pool.mu)
	par_pool.shutdown = true
	sync.cond_broadcast(&par_pool.work_cond)
	sync.mutex_unlock(&par_pool.mu)

	saved_alloc := context.allocator
	context.allocator = runtime.heap_allocator()
	for w in 1 ..< par_pool.n_workers {
		if par_pool.threads[w] != nil {
			thread.join(par_pool.threads[w])
			thread.destroy(par_pool.threads[w])
			par_pool.threads[w] = nil
		}
	}
	context.allocator = saved_alloc

	for w in 0 ..< par_pool.n_workers {
		vmem.arena_destroy(&par_pool.scratch_arenas[w])
		vmem.arena_destroy(&par_pool.stage_arenas[w])
		vmem.arena_destroy(&par_pool.persist_arenas[w])
	}
	par_pool.initialized = false
}
