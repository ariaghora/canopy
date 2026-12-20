package main

import "core:fmt"

// The module-level code of the program (the statements of every module, the function records and the defaults, and
// the registration of the globals) is not one long `main`: it is written as C functions `canopy_m<N>_init_<K>` of
// module N, and `main` calls them in order. A function holds a run of code of one module, so src/split.odin can give
// each module's start-up code to the file of that module. The order of the calls is the order the code had in `main`.

em_init_calls: [dynamic]string // the names of the start-up functions, in the order of their calls
em_init_open: bool // a start-up function is being written
em_init_owner: int // the module of the open one
em_init_seq: map[int]int // module -> number of its start-up functions so far

em_init_reset :: proc() {
	clear(&em_init_calls)
	clear(&em_init_seq)
	em_init_open = false
	em_init_owner = 0
}

// The module whose start-up function takes the code of the statement `s`.
em_stmt_owner :: proc(s: u32) -> int {
	if !source_is_combined || len(source_units) == 0 {
		return 0
	}
	return unit_of_pos(nodes[s].pos)
}

// Make sure the code that follows goes into a start-up function of module `owner` (the open one, or a new one).
em_init_switch :: proc(owner: int) {
	if em_init_open && em_init_owner == owner {
		return
	}
	em_init_close()
	k := em_init_seq[owner]
	em_init_seq[owner] = k + 1
	name := fmt.aprintf("canopy_m%d_init_%d", ld_tag(owner), k)
	append(&em_init_calls, name)
	em_tmp = 0
	em_ind = 0
	em_ln("static void ", name, "(void) {")
	em_ind = 1
	if em_use_mod_frames {
		mname := "__main__"
		if owner > 0 && owner < len(ld_modules) {
			mname = ld_shown_name(owner)
		}
		em_ln("rt_mod_frame_push(", emf_c_lit(mname), ");")
	}
	em_init_open = true
	em_init_owner = owner
}

em_init_close :: proc() {
	if em_init_open {
		if em_use_mod_frames {
			em_ln("rt_mod_frame_pop();")
		}
		em_ind = 0
		em_ln("}")
		em_ln()
		em_init_open = false
	}
}
