package main

import "core:fmt"

// Native cores: the modules that are C in CPython (`_random`, `itertools`, ...), written in C under runtime/rt_core*.inc (docs/DESIGN.md,
// "Native cores"). Rule: a module that is Python in CPython is never written here; only the C parts are.
//
// What the compiler does with one:
//   import m [as x]        the name is a module alias of kind .Native (src/modules.odin). `x.name` is an attribute load of type Value, emitted as
//                          rt_native_attr("m", "name"); `x.f(args)` is a call through that value; `x` alone is the module value rt_native_module("m").
//   from m import a as b   rewritten before the checker runs into `b = <hidden alias of m>.a` (native_desugar_imports): a plain module variable.
//   class C(x.K):          K a native class listed in NATIVE_BASES: the base is the C class descriptor, and the instance struct of C (and of every
//                          class below it) reserves the bytes of the native struct right after the rt_obj header.
// The attribute names are not checked here: rt_native_attr raises AttributeError at run time when the module has no such name.
// A module can have a missing name in CPython too (`from m import a` is an ImportError there, an AttributeError here: docs/GAPS.md).

ATTR_NATIVE :: u32(40) // `Attribute.d` of `m.name` (c = interned module name) and `Name.d` of the bare alias `m` (c = module name): a native core
ATTR_MOD_GLOBAL :: u32(41) // `Name.d` of an unbound name in a Lib/third-party module: dynamic lookup in sys.modules[c].__dict__ (NameError if absent)

Native_Module :: struct {
	name:    string,
	exports: []string, // the names `from m import *` binds
	methods: []string, // the method names of its classes: known attribute names, so that `o.method(...)` on a value of unknown type compiles
	hidden:  []string, // the other attributes the module has (underscore names, which `import *` leaves out): what `from m import name` can still bind
}

NATIVE_MODULES := [?]Native_Module {
	{name = "_random", exports = []string{"Random"}, methods = []string{"random", "seed", "getstate", "setstate", "getrandbits"}},
	{
		name = "itertools",
		exports = []string{"count", "repeat", "accumulate", "chain", "compress", "filterfalse", "takewhile", "dropwhile", "starmap", "islice", "cycle", "permutations", "product", "combinations", "combinations_with_replacement", "zip_longest", "groupby", "batched"},
		methods = []string{"from_iterable"},
	},
	{
		name = "posix",
		exports = []string{
			"environ", "putenv", "unsetenv", "cpu_count", "urandom", "strerror", "register_at_fork", "stat", "lstat", "fstat", "getcwd", "getcwdb",
			"getuid", "geteuid", "getgid", "getegid", "getpid", "getppid", "isatty", "readlink", "mkdir", "rmdir", "rename", "fspath", "scandir", "fork", "execv", "execve", "waitpid", "waitstatus_to_exitcode",
			"WIFSTOPPED", "error", "stat_result", "DirEntry", "O_RDONLY", "O_NONBLOCK",
			"WSTOPSIG", "WNOHANG", "pipe", "dup", "kill", "set_blocking",
			"get_blocking", "get_inheritable", "set_inheritable", "setsid", "openpty",
			"terminal_size", "get_terminal_size", "uname", "uname_result",
			"open", "close", "read", "write", "O_WRONLY", "O_RDWR", "O_APPEND", "O_CREAT", "O_EXCL", "O_TRUNC", "O_CLOEXEC",
			"O_NOFOLLOW", "O_DIRECTORY", "O_NOCTTY", "O_SYNC", "O_DSYNC",
			"unlink", "remove",
			"access", "chmod", "symlink", "lseek", "listdir", "F_OK", "R_OK", "W_OK", "X_OK", "SEEK_SET", "SEEK_CUR", "SEEK_END",
			"sysconf", "sysconf_names",
		},
		methods = []string{"is_dir", "is_file", "is_symlink", "inode", "close", "columns", "lines", "sysname", "nodename", "release", "version", "machine"},
		hidden = []string{"_exit", "_have_functions", "_create_environ"},
	},
	{name = "_weakref", exports = []string{"ref", "ReferenceType", "proxy", "ProxyType", "CallableProxyType", "getweakrefcount", "getweakrefs", "_remove_dead_weakref"}},
	{
		name = "_abc",
		exports = []string{"get_cache_token", "_abc_init", "_abc_register", "_abc_instancecheck", "_abc_subclasscheck", "_get_dump", "_reset_registry", "_reset_caches"},
	},
	{name = "_bisect", exports = []string{"bisect_left", "bisect_right", "insort_left", "insort_right"}},
	{name = "_operator", exports = []string{"index", "add"}, hidden = []string{"__doc__"}},
	{
		name = "_sha2",
		exports = []string{"sha224", "sha256", "sha384", "sha512"},
		methods = []string{"update", "digest", "hexdigest", "copy", "name", "digest_size", "block_size"},
	},
	{
		name = "builtins",
		exports = []string{
			"abs", "len", "repr", "ord", "chr", "all", "any", "open", "int", "float", "bool", "str", "list", "dict", "tuple", "set", "frozenset", "range", "type", "bytes",
			"object", "property", "classmethod", "staticmethod", "frozendict", "complex", "super", "slice", "sentinel",
			"bytearray", "memoryview", "BaseException", "Ellipsis", "NotImplemented", "input", "__debug__",
			"eval", "exec", "compile", "__import__",
		},
	},
	{
		name = "_io",
		exports = []string{
			"DEFAULT_BUFFER_SIZE", "BlockingIOError", "UnsupportedOperation",
			"open", "open_code", "text_encoding",
			"FileIO", "BytesIO", "StringIO",
			"BufferedReader", "BufferedWriter", "BufferedRandom", "BufferedRWPair",
			"TextIOWrapper", "IncrementalNewlineDecoder",
		},
		methods = []string{
			"read", "read1", "readall", "readinto", "readinto1", "peek", "readline", "readlines",
			"write", "writelines", "flush", "seek", "tell", "truncate", "close", "detach",
			"fileno", "isatty", "readable", "writable", "seekable", "getvalue", "getbuffer",
			"reconfigure", "decode", "getstate", "setstate", "reset",
			"closed", "closefd", "mode", "name", "raw", "buffer", "encoding", "errors",
			"newlines", "line_buffering", "write_through",
			"_checkClosed", "_checkReadable", "_checkWritable", "_checkSeekable",
		},
		hidden = []string{"_IOBase", "_RawIOBase", "_BufferedIOBase", "_TextIOBase"},
	},
	{
		name = "time",
		exports = []string{
			"time", "time_ns", "monotonic", "monotonic_ns", "perf_counter", "perf_counter_ns",
			"process_time", "process_time_ns", "thread_time", "thread_time_ns",
			"clock_gettime", "clock_gettime_ns", "clock_getres", "get_clock_info",
			"sleep", "gmtime", "localtime", "mktime", "strftime", "strptime",
			"asctime", "ctime", "tzset", "struct_time",
			"timezone", "altzone", "daylight", "tzname",
			"CLOCK_REALTIME", "CLOCK_MONOTONIC", "CLOCK_PROCESS_CPUTIME_ID", "CLOCK_THREAD_CPUTIME_ID", "CLOCK_MONOTONIC_RAW",
		},
		methods = []string{
			"tm_year", "tm_mon", "tm_mday", "tm_hour", "tm_min", "tm_sec", "tm_wday", "tm_yday", "tm_isdst",
			"tm_zone", "tm_gmtoff", "n_fields", "n_sequence_fields", "n_unnamed_fields",
			"implementation", "monotonic", "adjustable", "resolution",
		},
		hidden = []string{"_STRUCT_TM_ITEMS"},
	},
	{
		name = "_thread",
		exports = []string{
			"error", "LockType", "lock", "RLock", "TIMEOUT_MAX", "daemon_threads_allowed",
			"allocate_lock", "allocate", "get_ident", "get_native_id", "stack_size",
			"exit", "exit_thread", "start_new_thread", "start_new", "start_joinable_thread", "interrupt_main",
		},
		methods = []string{
			"acquire", "acquire_lock", "release", "release_lock", "locked", "locked_lock",
			"_is_owned", "_release_save", "_acquire_restore", "_at_fork_reinit",
			"exc_type", "exc_value", "exc_traceback", "thread",
			"ident", "is_done", "_set_done", "join",
		},
		hidden = []string{"_local", "_count", "_get_main_thread_ident", "_excepthook", "_ExceptHookArgs", "_shutdown", "_is_main_interpreter", "_ThreadHandle", "_make_thread_handle"},
	},
	{
		name = "atexit",
		exports = []string{"register", "unregister"},
		hidden = []string{"_clear", "_ncallbacks", "_run_exitfuncs"},
	},
	{
		name = "gc",
		exports = []string{"collect", "enable", "disable", "isenabled", "get_threshold", "set_threshold", "get_count", "is_tracked", "is_finalized", "callbacks", "garbage"},
	},
	{
		name = "_collections",
		exports = []string{"deque", "defaultdict"},
		methods = []string{"appendleft", "popleft", "extendleft", "rotate", "maxlen", "default_factory"},
		hidden = []string{"_count_elements", "_tuplegetter"},
	},
	{
		name = "_sre",
		exports = []string{
			"CODESIZE", "MAGIC", "MAXREPEAT", "MAXGROUPS", "copyright",
			"getcodesize", "compile", "template",
			"ascii_tolower", "ascii_iscased", "unicode_tolower", "unicode_iscased",
		},
		methods = []string{
			"match", "prefixmatch", "search", "fullmatch", "split", "findall", "finditer",
			"sub", "subn", "scanner",
			"pattern", "flags", "groups", "groupindex",
			"group", "groupdict", "start", "end", "span", "expand",
			"pos", "endpos", "lastindex", "lastgroup", "re", "string", "regs",
		},
	},
	{
		name = "_types",
		exports = []string{
			"AsyncGeneratorType", "BuiltinFunctionType", "BuiltinMethodType", "CapsuleType", "CellType",
			"ClassMethodDescriptorType", "CodeType", "CoroutineType", "EllipsisType", "FrameLocalsProxyType",
			"FrameType", "FunctionType", "GeneratorType", "GenericAlias", "GetSetDescriptorType",
			"LambdaType", "LazyImportType", "MappingProxyType", "MemberDescriptorType", "MethodDescriptorType",
			"MethodType", "MethodWrapperType", "ModuleType", "NoneType", "NotImplementedType",
			"SimpleNamespace", "TracebackType", "UnionType", "WrapperDescriptorType",
		},
	},
	{
		name = "_codecs",
		exports = []string{
			"_normalize_encoding", "_unregister_error",
			"ascii_decode", "ascii_encode",
			"charmap_build", "charmap_decode", "charmap_encode",
			"decode", "encode",
			"escape_decode", "escape_encode",
			"latin_1_decode", "latin_1_encode",
			"lookup", "lookup_error",
			"raw_unicode_escape_decode", "raw_unicode_escape_encode",
			"readbuffer_encode",
			"register", "register_error",
			"unicode_escape_decode", "unicode_escape_encode",
			"unregister",
			"utf_16_be_decode", "utf_16_be_encode",
			"utf_16_decode", "utf_16_encode", "utf_16_ex_decode",
			"utf_16_le_decode", "utf_16_le_encode",
			"utf_32_be_decode", "utf_32_be_encode",
			"utf_32_decode", "utf_32_encode", "utf_32_ex_decode",
			"utf_32_le_decode", "utf_32_le_encode",
			"utf_7_decode", "utf_7_encode",
			"utf_8_decode", "utf_8_encode",
		},
	},
	{
		name = "errno",
		exports = []string{
			"errorcode", "EPERM", "ENOENT", "ESRCH", "EINTR", "EIO", "ENXIO", "E2BIG", "ENOEXEC", "EBADF", "ECHILD", "EDEADLK", "ENOMEM", "EACCES",
			"EFAULT", "ENOTBLK", "EBUSY", "EEXIST", "EXDEV", "ENODEV", "ENOTDIR", "EISDIR", "EINVAL", "ENFILE", "EMFILE", "ENOTTY", "ETXTBSY", "EFBIG",
			"ENOSPC", "ESPIPE", "EROFS", "EMLINK", "EPIPE", "EDOM", "ERANGE", "EAGAIN", "EWOULDBLOCK", "EINPROGRESS", "EALREADY", "ENOTSOCK",
			"EDESTADDRREQ", "EMSGSIZE", "EPROTOTYPE", "ENOPROTOOPT", "EPROTONOSUPPORT", "ESOCKTNOSUPPORT", "ENOTSUP", "EPFNOSUPPORT",
			"EAFNOSUPPORT", "EADDRINUSE", "EADDRNOTAVAIL", "ENETDOWN", "ENETUNREACH", "ENETRESET", "ECONNABORTED", "ECONNRESET", "ENOBUFS",
			"EISCONN", "ENOTCONN", "ESHUTDOWN", "ETOOMANYREFS", "ETIMEDOUT", "ECONNREFUSED", "ELOOP", "ENAMETOOLONG", "EHOSTDOWN", "EHOSTUNREACH",
			"ENOTEMPTY", "EPROCLIM", "EUSERS", "EDQUOT", "ESTALE", "EREMOTE", "EBADRPC", "ERPCMISMATCH", "EPROGUNAVAIL", "EPROGMISMATCH",
			"EPROCUNAVAIL", "ENOLCK", "ENOSYS", "EFTYPE", "EAUTH", "ENEEDAUTH", "EPWROFF", "EDEVERR", "EOVERFLOW", "EBADEXEC", "EBADARCH",
			"ESHLIBVERS", "EBADMACHO", "ECANCELED", "EIDRM", "ENOMSG", "EILSEQ", "ENOATTR", "EBADMSG", "EMULTIHOP", "ENODATA", "ENOLINK", "ENOSR",
			"ENOSTR", "EPROTO", "ETIME", "EOPNOTSUPP", "ENOPOLICY", "ENOTRECOVERABLE", "EOWNERDEAD", "EQFULL", "ENOTCAPABLE",
		},
	},
	{
		name = "cmath",
		exports = []string{
			"acos", "acosh", "asin", "asinh", "atan", "atanh",
			"cos", "cosh", "e", "exp", "inf", "infj",
			"isclose", "isfinite", "isinf", "isnan",
			"log", "log10", "nan", "nanj", "phase", "pi", "polar", "rect",
			"sin", "sinh", "sqrt", "tan", "tanh", "tau",
		},
	},
	{
		name = "_contextvars",
		exports = []string{"ContextVar", "Context", "Token", "copy_context"},
		methods = []string{"get", "set", "reset", "run", "copy", "items", "keys", "values", "name", "var", "old_value", "MISSING"},
	},
	{
		name = "_string",
		exports = []string{"formatter_parser", "formatter_field_name_split"},
	},
	{
		name = "_opcode",
		exports = []string{
			"ENABLE_SPECIALIZATION", "stack_effect", "is_valid",
			"has_arg", "has_const", "has_name", "has_jump", "has_free", "has_local", "has_exc",
			"get_specialization_stats", "get_executor", "get_nb_ops",
			"get_intrinsic1_descs", "get_intrinsic2_descs", "get_special_method_names",
		},
	},
	{
		name = "_signal",
		exports = []string{
			"SIG_DFL", "SIG_IGN", "NSIG",
			"SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGIOT", "SIGEMT",
			"SIGFPE", "SIGKILL", "SIGBUS", "SIGSEGV", "SIGSYS", "SIGPIPE", "SIGALRM", "SIGTERM",
			"SIGURG", "SIGSTOP", "SIGTSTP", "SIGCONT", "SIGCHLD", "SIGTTIN", "SIGTTOU", "SIGIO",
			"SIGXCPU", "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGINFO", "SIGUSR1", "SIGUSR2",
			"SIG_BLOCK", "SIG_UNBLOCK", "SIG_SETMASK",
			"ITIMER_REAL", "ITIMER_VIRTUAL", "ITIMER_PROF", "ItimerError",
			"default_int_handler", "signal", "getsignal", "raise_signal", "strsignal", "valid_signals",
			"alarm", "pause", "set_wakeup_fd", "pthread_kill", "pthread_sigmask",
			"sigpending", "sigwait", "siginterrupt", "getitimer", "setitimer",
		},
	},
	{
		name = "_imp",
		exports = []string{
			"acquire_lock", "release_lock", "lock_held", "is_builtin", "is_frozen", "is_frozen_package",
			"extension_suffixes", "source_hash", "get_frozen_object", "find_frozen", "init_frozen",
			"init_builtin", "create_builtin", "exec_builtin", "create_dynamic", "exec_dynamic",
			"check_hash_based_pycs", "pyc_magic_number_token",
		},
		hidden = []string{
			"_frozen_module_names", "_fix_co_filename", "_set_lazy_attributes",
			"_override_frozen_modules_for_tests", "_override_multi_interp_extensions_check",
		},
	},
	{
		name = "_struct",
		exports = []string{"Struct", "error", "calcsize", "pack", "pack_into", "unpack", "unpack_from", "iter_unpack"},
		methods = []string{"format", "size", "pack", "pack_into", "unpack", "unpack_from", "iter_unpack", "__length_hint__"},
		hidden = []string{"_clearcache", "__doc__"},
	},
	{
		name = "_typing",
		exports = []string{"_idfunc", "TypeVar", "ParamSpec", "TypeVarTuple", "ParamSpecArgs", "ParamSpecKwargs", "TypeAliasType", "Generic", "Union", "NoDefault"},
		methods = []string{
			"has_default", "args", "kwargs", "evaluate_bound", "evaluate_constraints", "evaluate_default", "evaluate_value",
			"type_repr", "Format", "ForwardRef", "get_annotations", "get_annotate_from_class_namespace",
			"call_annotate_function", "annotations_to_string", "VALUE", "VALUE_WITH_FAKE_GLOBALS", "FORWARDREF", "STRING",
			"evaluate", "_evaluate", "__forward_code__", "__forward_arg__", "__forward_module__", "__forward_is_argument__",
			"__forward_is_class__", "__forward_evaluated__", "__forward_value__", "__owner__", "__arg__", "__code__",
		},
		hidden = []string{"_annotationlib", "_getattr_static"},
	},
	{
		name = "_tokenize",
		exports = []string{"TokenizerIter"},
	},
	{
		name = "unicodedata",
		exports = []string{
			"lookup", "name", "decimal", "digit", "numeric",
			"category", "bidirectional", "combining", "east_asian_width", "mirrored",
			"decomposition", "normalize", "is_normalized",
			"unidata_version", "UCD", "ucd_3_2_0",
		},
		methods = []string{
			"lookup", "name", "decimal", "digit", "numeric",
			"category", "bidirectional", "combining", "east_asian_width", "mirrored",
			"decomposition", "normalize", "is_normalized", "unidata_version",
		},
	},
	{
		name = "array",
		exports = []string{"array", "ArrayType", "typecodes"},
		methods = []string{
			"typecode", "itemsize", "append", "extend", "insert", "pop", "remove", "index", "count",
			"clear", "reverse", "byteswap", "tolist", "tobytes", "frombytes", "fromlist",
			"fromunicode", "tounicode", "tofile", "fromfile", "buffer_info",
		},
		hidden = []string{"_array_reconstructor"},
	},
	{
		name = "_warnings",
		exports = []string{"warn", "warn_explicit", "filters"},
		methods = []string{"get", "set", "reset", "name"},
		hidden = []string{
			"_defaultaction", "_onceregistry", "_acquire_lock", "_release_lock",
			"_filters_mutated", "_filters_mutated_lock_held", "_warnings_context",
		},
	},
	{
		name = "_ast",
		exports = []string{
			"AST", "Add", "And", "AnnAssign", "Assert", "Assign", "AsyncFor", "AsyncFunctionDef", "AsyncWith",
			"Attribute", "AugAssign", "Await", "BinOp", "BitAnd", "BitOr", "BitXor", "BoolOp", "Break", "Call",
			"ClassDef", "Compare", "Constant", "Continue", "Del", "Delete", "Dict", "DictComp", "Div", "Eq",
			"ExceptHandler", "Expr", "Expression", "FloorDiv", "For", "FormattedValue", "FunctionDef", "FunctionType",
			"GeneratorExp", "Global", "Gt", "GtE", "If", "IfExp", "Import", "ImportFrom", "In", "Interactive",
			"Interpolation", "Invert", "Is", "IsNot", "JoinedStr", "LShift", "Lambda", "List", "ListComp", "Load",
			"Lt", "LtE", "MatMult", "Match", "MatchAs", "MatchClass", "MatchMapping", "MatchOr", "MatchSequence",
			"MatchSingleton", "MatchStar", "MatchValue", "Mod", "Module", "Mult", "Name", "NamedExpr", "Nonlocal",
			"Not", "NotEq", "NotIn", "Or", "ParamSpec", "Pass", "Pow", "PyCF_ALLOW_TOP_LEVEL_AWAIT", "PyCF_ONLY_AST",
			"PyCF_OPTIMIZED_AST", "PyCF_TYPE_COMMENTS", "RShift", "Raise", "Return", "Set", "SetComp", "Slice",
			"Starred", "Store", "Sub", "Subscript", "TemplateStr", "Try", "TryStar", "Tuple", "TypeAlias",
			"TypeIgnore", "TypeVar", "TypeVarTuple", "UAdd", "USub", "UnaryOp", "While", "With", "Yield", "YieldFrom",
			"alias", "arg", "arguments", "boolop", "cmpop", "comprehension", "excepthandler", "expr", "expr_context",
			"keyword", "match_case", "mod", "operator", "pattern", "stmt", "type_ignore", "type_param", "unaryop", "withitem",
		},
		methods = []string{
			"__match_args__", "__reduce__", "__replace__", "_attributes", "_field_types", "_fields",
			"annotation", "arg", "args", "argtypes", "asname", "attr", "bases", "body", "bound", "cases", "cause",
			"cls", "col_offset", "comparators", "context_expr", "conversion", "ctx", "decorator_list", "default_value",
			"defaults", "elt", "elts", "end_col_offset", "end_lineno", "exc", "finalbody", "format_spec", "func",
			"generators", "guard", "handlers", "id", "ifs", "is_async", "is_lazy", "items", "iter", "key", "keys",
			"keywords", "kind", "kw_defaults", "kwarg", "kwd_attrs", "kwd_patterns", "kwonlyargs", "left", "level",
			"lineno", "lower", "module", "msg", "name", "names", "op", "operand", "ops", "optional_vars", "orelse",
			"pattern", "patterns", "posonlyargs", "rest", "returns", "right", "simple", "slice", "step", "str",
			"subject", "tag", "target", "targets", "test", "type", "type_comment", "type_ignores", "type_params",
			"upper", "value", "values", "vararg",
		},
		hidden = []string{"_is_abstract", "__doc__"},
	},
	{
		name = "marshal",
		exports = []string{"dump", "dumps", "load", "loads", "version"},
	},
	{
		name = "_ctypes",
		exports = []string{
			"_SimpleCData", "Structure", "Union", "Array", "_Pointer", "CFuncPtr", "CField",
			"ArgumentError", "FormatError",
			"PyObj_FromPtr", "Py_INCREF", "Py_DECREF",
			"sizeof", "alignment", "addressof", "byref", "resize", "buffer_info",
			"get_errno", "set_errno",
			"RTLD_LOCAL", "RTLD_GLOBAL", "SIZEOF_TIME_T", "CTYPES_MAX_ARGCOUNT",
			"FUNCFLAG_CDECL", "FUNCFLAG_PYTHONAPI", "FUNCFLAG_USE_ERRNO", "FUNCFLAG_USE_LASTERROR",
			"dlopen", "dlsym", "dlclose", "call_function", "call_cdeclfunction",
			"_memmove_addr", "_memset_addr", "_string_at_addr", "_wstring_at_addr", "_cast_addr", "_memoryview_at_addr",
			"_unpickle", "_dyld_shared_cache_contains_path",
		},
		methods = []string{
			"value", "raw", "contents", "from_buffer", "from_buffer_copy", "from_address", "from_param", "in_dll", "set_type",
			"offset", "size", "byte_offset", "byte_size", "bit_offset", "bit_size", "is_bitfield", "is_anonymous",
			"restype", "argtypes", "errcheck", "_b_base_", "_b_needsfree_", "_objects", "_obj",
			"_type_", "_length_", "_fields_", "_pack_", "_anonymous_", "_flags_", "_restype_", "_argtypes_", "_swappedbytes_",
			"__ctype_le__", "__ctype_be__", "__pointer_type__", "__ctypes_from_outparam__",
		},
		hidden = []string{"__doc__", "__getattr__", "_CData"},
	},
	{
		name = "_cffi_backend",
		exports = []string{
			"CType", "CField", "FFI", "Lib", "CLibrary", "buffer", "error", "FFI_DEFAULT_ABI", "FFI_CDECL",
			"RTLD_LAZY", "RTLD_NOW", "RTLD_LOCAL", "RTLD_GLOBAL",
			"new_void_type", "new_primitive_type", "new_pointer_type", "new_array_type", "new_struct_type", "new_union_type",
			"complete_struct_or_union", "new_enum_type", "new_function_type", "newp", "cast", "typeof", "sizeof", "alignof",
			"typeoffsetof", "rawaddressof", "string", "unpack", "from_buffer", "memmove", "callback", "gcp", "release",
			"load_library", "getcname", "get_errno", "set_errno", "newp_handle", "from_handle",
		},
		methods = []string{
			"new", "cast", "typeof", "sizeof", "alignof", "offsetof", "addressof", "string", "unpack", "buffer", "from_buffer",
			"memmove", "gc", "release", "callback", "getctype", "new_handle", "from_handle", "list_types", "integer_const",
			"def_extern", "load_function", "read_variable", "write_variable", "close_lib", "new_allocator", "dlopen", "cdef",
		},
		hidden = []string{"__version__", "__doc__", "_CDataBase", "__CDataOwn", "__FFIFunctionWrapper", "_get_types", "_init_cffi_1_0_external_module", "_load_ext"},
	},
	{
		name = "select",
		exports = []string{
			"select", "poll", "error", "PIPE_BUF",
			"POLLIN", "POLLPRI", "POLLOUT", "POLLERR", "POLLHUP", "POLLNVAL",
			"POLLRDNORM", "POLLRDBAND", "POLLWRNORM", "POLLWRBAND",
		},
		methods = []string{"register", "modify", "unregister", "poll"},
	},
	{
		name = "_posixsubprocess",
		exports = []string{"fork_exec"},
	},
	{
		name = "termios",
		exports = []string{
			"error",
			"tcgetattr", "tcsetattr", "tcsendbreak", "tcdrain", "tcflush", "tcflow",
			"tcgetwinsize", "tcsetwinsize",
			"IGNBRK", "BRKINT", "IGNPAR", "PARMRK", "INPCK", "ISTRIP", "INLCR", "IGNCR", "ICRNL",
			"IXON", "IXANY", "IXOFF", "IMAXBEL", "IUTF8",
			"OPOST", "ONLCR", "OCRNL", "ONOCR", "ONLRET", "OFILL", "OFDEL", "ONOEOT", "OXTABS",
			"NLDLY", "NL0", "NL1", "NL2", "NL3",
			"CRDLY", "CR0", "CR1", "CR2", "CR3",
			"TABDLY", "TAB0", "TAB1", "TAB2", "TAB3",
			"BSDLY", "BS0", "BS1", "VTDLY", "VT0", "VT1", "FFDLY", "FF0", "FF1",
			"CIGNORE", "CSIZE", "CS5", "CS6", "CS7", "CS8", "CSTOPB", "CREAD", "PARENB", "PARODD",
			"HUPCL", "CLOCAL", "CCTS_OFLOW", "CRTS_IFLOW", "CDTR_IFLOW", "CDSR_OFLOW", "CCAR_OFLOW",
			"CRTSCTS", "MDMBUF",
			"ISIG", "ICANON", "ECHO", "ECHOE", "ECHOK", "ECHONL", "ECHOCTL", "ECHOPRT", "ECHOKE",
			"FLUSHO", "NOFLSH", "TOSTOP", "PENDIN", "IEXTEN", "ALTWERASE", "EXTPROC", "NOKERNINFO",
			"NCCS", "VINTR", "VQUIT", "VERASE", "VKILL", "VEOF", "VTIME", "VMIN", "VSTART", "VSTOP",
			"VSUSP", "VDSUSP", "VEOL", "VREPRINT", "VDISCARD", "VWERASE", "VLNEXT", "VEOL2", "VSTATUS",
			"_POSIX_VDISABLE",
			"CEOF", "CEOL", "CEOT", "CERASE", "CFLUSH", "CINTR", "CKILL", "CLNEXT", "CQUIT", "CRPRNT",
			"CSTART", "CSTOP", "CSUSP", "CDSUSP", "CWERASE",
			"B0", "B50", "B75", "B110", "B134", "B150", "B200", "B300", "B600", "B1200", "B1800",
			"B2400", "B4800", "B7200", "B9600", "B14400", "B19200", "B28800", "B38400", "B57600",
			"B76800", "B115200", "B230400", "EXTA", "EXTB",
			"TCSANOW", "TCSADRAIN", "TCSAFLUSH", "TCSASOFT",
			"TCIFLUSH", "TCOFLUSH", "TCIOFLUSH", "TCOOFF", "TCOON", "TCIOFF", "TCION",
			"FIOASYNC", "FIOCLEX", "FIONBIO", "FIONCLEX", "FIONREAD",
			"TIOCCONS", "TIOCEXCL", "TIOCGETD", "TIOCGPGRP", "TIOCGSIZE", "TIOCGWINSZ",
			"TIOCMBIC", "TIOCMBIS", "TIOCMGET", "TIOCMSET",
			"TIOCM_CAR", "TIOCM_CD", "TIOCM_CTS", "TIOCM_DSR", "TIOCM_DTR", "TIOCM_LE",
			"TIOCM_RI", "TIOCM_RNG", "TIOCM_RTS", "TIOCM_SR", "TIOCM_ST",
			"TIOCNOTTY", "TIOCNXCL", "TIOCOUTQ", "TIOCPKT", "TIOCPKT_DATA", "TIOCPKT_DOSTOP",
			"TIOCPKT_FLUSHREAD", "TIOCPKT_FLUSHWRITE", "TIOCPKT_NOSTOP", "TIOCPKT_START", "TIOCPKT_STOP",
			"TIOCSCTTY", "TIOCSETD", "TIOCSPGRP", "TIOCSSIZE", "TIOCSTI", "TIOCSWINSZ",
		},
	},
	{
		name = "fcntl",
		exports = []string{
			"fcntl", "ioctl", "flock", "lockf",
			"F_DUPFD", "F_DUPFD_CLOEXEC", "F_GETFD", "F_SETFD", "F_GETFL", "F_SETFL",
			"F_GETOWN", "F_SETOWN", "F_GETLK", "F_SETLK", "F_SETLKW",
			"F_RDLCK", "F_WRLCK", "F_UNLCK", "FD_CLOEXEC", "FASYNC",
			"F_FULLFSYNC", "F_GETPATH", "F_NOCACHE", "F_RDAHEAD",
			"F_GETNOSIGPIPE", "F_SETNOSIGPIPE", "F_GETLEASE", "F_SETLEASE",
			"F_OFD_GETLK", "F_OFD_SETLK", "F_OFD_SETLKW",
			"LOCK_SH", "LOCK_EX", "LOCK_NB", "LOCK_UN",
		},
	},
	{
		name = "_socket",
		exports = []string{
			"socket", "SocketType", "error", "timeout", "gaierror", "herror", "has_ipv6",
			"socketpair", "dup", "close", "getdefaulttimeout", "setdefaulttimeout",
			"gethostname", "gethostbyname", "gethostbyname_ex", "gethostbyaddr",
			"getservbyname", "getservbyport", "getprotobyname",
			"getaddrinfo", "getnameinfo",
			"inet_aton", "inet_ntoa", "inet_pton", "inet_ntop",
			"htons", "ntohs", "htonl", "ntohl",
			"if_nameindex", "if_nametoindex", "if_indextoname",
			"CMSG_LEN", "CMSG_SPACE",
			"AF_UNSPEC", "AF_UNIX", "AF_INET", "AF_INET6", "AF_SNA", "AF_DECnet", "AF_APPLETALK",
			"AF_ROUTE", "AF_LINK", "AF_IPX", "AF_SYSTEM", "PF_SYSTEM",
			"SOCK_STREAM", "SOCK_DGRAM", "SOCK_RAW", "SOCK_RDM", "SOCK_SEQPACKET",
			"SHUT_RD", "SHUT_WR", "SHUT_RDWR",
			"SOMAXCONN", "SOL_SOCKET", "SOL_IP", "SOL_TCP", "SOL_UDP",
			"SO_DEBUG", "SO_ACCEPTCONN", "SO_REUSEADDR", "SO_KEEPALIVE", "SO_DONTROUTE",
			"SO_BROADCAST", "SO_USELOOPBACK", "SO_LINGER", "SO_OOBINLINE", "SO_REUSEPORT",
			"SO_SNDBUF", "SO_RCVBUF", "SO_SNDLOWAT", "SO_RCVLOWAT", "SO_SNDTIMEO", "SO_RCVTIMEO",
			"SO_ERROR", "SO_TYPE", "SO_BINDTODEVICE", "SCM_RIGHTS", "SCM_CREDS", "LOCAL_PEERCRED",
			"IPPROTO_IP", "IPPROTO_HOPOPTS", "IPPROTO_ICMP", "IPPROTO_IGMP", "IPPROTO_GGP",
			"IPPROTO_IPV4", "IPPROTO_IPIP", "IPPROTO_TCP", "IPPROTO_EGP", "IPPROTO_PUP",
			"IPPROTO_UDP", "IPPROTO_IDP", "IPPROTO_TP", "IPPROTO_XTP", "IPPROTO_IPV6",
			"IPPROTO_ROUTING", "IPPROTO_FRAGMENT", "IPPROTO_RSVP", "IPPROTO_GRE", "IPPROTO_ESP",
			"IPPROTO_AH", "IPPROTO_ICMPV6", "IPPROTO_NONE", "IPPROTO_DSTOPTS", "IPPROTO_HELLO",
			"IPPROTO_ND", "IPPROTO_EON", "IPPROTO_PIM", "IPPROTO_IPCOMP", "IPPROTO_SCTP",
			"IPPROTO_RAW", "IPPROTO_MAX",
			"IP_OPTIONS", "IP_HDRINCL", "IP_TOS", "IP_TTL", "IP_RECVOPTS", "IP_RECVRETOPTS",
			"IP_RECVDSTADDR", "IP_RETOPTS", "IP_MULTICAST_IF", "IP_MULTICAST_TTL", "IP_MULTICAST_LOOP",
			"IP_ADD_MEMBERSHIP", "IP_DROP_MEMBERSHIP", "IP_DEFAULT_MULTICAST_TTL",
			"IP_DEFAULT_MULTICAST_LOOP", "IP_MAX_MEMBERSHIPS", "IP_RECVTTL", "IP_PKTINFO",
			"IP_RECVTOS", "IP_ADD_SOURCE_MEMBERSHIP", "IP_DROP_SOURCE_MEMBERSHIP",
			"IP_BLOCK_SOURCE", "IP_UNBLOCK_SOURCE",
			"IPV6_JOIN_GROUP", "IPV6_LEAVE_GROUP", "IPV6_MULTICAST_HOPS", "IPV6_MULTICAST_IF",
			"IPV6_MULTICAST_LOOP", "IPV6_UNICAST_HOPS", "IPV6_V6ONLY", "IPV6_CHECKSUM",
			"IPV6_DONTFRAG", "IPV6_DSTOPTS", "IPV6_HOPLIMIT", "IPV6_HOPOPTS", "IPV6_NEXTHOP",
			"IPV6_PATHMTU", "IPV6_PKTINFO", "IPV6_RECVDSTOPTS", "IPV6_RECVHOPLIMIT",
			"IPV6_RECVHOPOPTS", "IPV6_RECVPATHMTU", "IPV6_RECVPKTINFO", "IPV6_RECVRTHDR",
			"IPV6_RECVTCLASS", "IPV6_RTHDR", "IPV6_RTHDRDSTOPTS", "IPV6_RTHDR_TYPE_0",
			"IPV6_TCLASS", "IPV6_USE_MIN_MTU",
			"TCP_NODELAY", "TCP_MAXSEG", "TCP_KEEPALIVE", "TCP_KEEPINTVL", "TCP_KEEPCNT",
			"TCP_FASTOPEN", "TCP_NOTSENT_LOWAT", "TCP_CONNECTION_INFO",
			"MSG_OOB", "MSG_PEEK", "MSG_DONTROUTE", "MSG_EOR", "MSG_TRUNC", "MSG_CTRUNC",
			"MSG_WAITALL", "MSG_DONTWAIT", "MSG_EOF", "MSG_NOSIGNAL",
			"AI_PASSIVE", "AI_CANONNAME", "AI_NUMERICHOST", "AI_NUMERICSERV", "AI_V4MAPPED",
			"AI_V4MAPPED_CFG", "AI_ALL", "AI_ADDRCONFIG", "AI_DEFAULT", "AI_MASK",
			"NI_MAXHOST", "NI_MAXSERV", "NI_NOFQDN", "NI_NUMERICHOST", "NI_NAMEREQD",
			"NI_NUMERICSERV", "NI_DGRAM",
			"EAI_ADDRFAMILY", "EAI_AGAIN", "EAI_BADFLAGS", "EAI_FAIL", "EAI_FAMILY",
			"EAI_MEMORY", "EAI_NODATA", "EAI_NONAME", "EAI_SERVICE", "EAI_SOCKTYPE",
			"EAI_SYSTEM", "EAI_BADHINTS", "EAI_PROTOCOL", "EAI_OVERFLOW", "EAI_MAX",
			"INADDR_ANY", "INADDR_BROADCAST", "INADDR_LOOPBACK", "INADDR_UNSPEC_GROUP",
			"INADDR_ALLHOSTS_GROUP", "INADDR_MAX_LOCAL_GROUP", "INADDR_NONE",
			"IPPORT_RESERVED", "IPPORT_USERRESERVED",
		},
		methods = []string{
			"fileno", "close", "detach", "bind", "listen", "_accept", "accept",
			"connect", "connect_ex", "send", "sendall", "sendto",
			"recv", "recv_into", "recvfrom", "recvfrom_into",
			"shutdown", "setsockopt", "getsockopt", "getsockname", "getpeername",
			"setblocking", "getblocking", "settimeout", "gettimeout",
			"family", "type", "proto", "timeout",
			"dup", "makefile", "sendfile", "get_inheritable", "set_inheritable",
		},
	},
	{
		name = "binascii",
		exports = []string{
			"Error", "Incomplete",
			"ASCII85_ALPHABET", "BASE32HEX_ALPHABET", "BASE32_ALPHABET", "BASE64_ALPHABET",
			"BASE85_ALPHABET", "BINHEX_ALPHABET", "CRYPT_ALPHABET", "URLSAFE_BASE64_ALPHABET",
			"UU_ALPHABET", "Z85_ALPHABET",
			"a2b_ascii85", "a2b_base32", "a2b_base64", "a2b_base85", "a2b_hex", "a2b_qp", "a2b_uu",
			"b2a_ascii85", "b2a_base32", "b2a_base64", "b2a_base85", "b2a_hex", "b2a_qp", "b2a_uu",
			"crc32", "crc_hqx", "hexlify", "unhexlify",
		},
	},
	{
		name = "_sqlite3",
		exports = []string{
			"Blob", "Connection", "Cursor", "Row", "PrepareProtocol",
			"Error", "Warning", "InterfaceError", "DatabaseError", "DataError",
			"OperationalError", "IntegrityError", "InternalError", "ProgrammingError", "NotSupportedError",
			"connect", "complete_statement", "enable_callback_tracebacks",
			"register_adapter", "register_converter", "adapt", "adapters", "converters",
			"sqlite_version", "sqlite_version_info", "threadsafety",
			"PARSE_DECLTYPES", "PARSE_COLNAMES", "LEGACY_TRANSACTION_CONTROL",
			"SQLITE_KEYWORDS",
			"SQLITE_OK", "SQLITE_OK_LOAD_PERMANENTLY", "SQLITE_OK_SYMLINK",
			"SQLITE_ERROR", "SQLITE_ERROR_MISSING_COLLSEQ", "SQLITE_ERROR_RETRY", "SQLITE_ERROR_SNAPSHOT",
			"SQLITE_INTERNAL", "SQLITE_PERM", "SQLITE_ABORT", "SQLITE_ABORT_ROLLBACK",
			"SQLITE_BUSY", "SQLITE_BUSY_RECOVERY", "SQLITE_BUSY_SNAPSHOT", "SQLITE_BUSY_TIMEOUT",
			"SQLITE_LOCKED", "SQLITE_LOCKED_SHAREDCACHE", "SQLITE_LOCKED_VTAB",
			"SQLITE_NOMEM", "SQLITE_READONLY", "SQLITE_READONLY_CANTINIT", "SQLITE_READONLY_CANTLOCK",
			"SQLITE_READONLY_DBMOVED", "SQLITE_READONLY_DIRECTORY", "SQLITE_READONLY_RECOVERY", "SQLITE_READONLY_ROLLBACK",
			"SQLITE_INTERRUPT", "SQLITE_IOERR", "SQLITE_IOERR_ACCESS", "SQLITE_IOERR_AUTH",
			"SQLITE_IOERR_BEGIN_ATOMIC", "SQLITE_IOERR_BLOCKED", "SQLITE_IOERR_CHECKRESERVEDLOCK",
			"SQLITE_IOERR_CLOSE", "SQLITE_IOERR_COMMIT_ATOMIC", "SQLITE_IOERR_CONVPATH",
			"SQLITE_IOERR_CORRUPTFS", "SQLITE_IOERR_DATA", "SQLITE_IOERR_DELETE", "SQLITE_IOERR_DELETE_NOENT",
			"SQLITE_IOERR_DIR_CLOSE", "SQLITE_IOERR_DIR_FSYNC", "SQLITE_IOERR_FSTAT", "SQLITE_IOERR_FSYNC",
			"SQLITE_IOERR_GETTEMPPATH", "SQLITE_IOERR_LOCK", "SQLITE_IOERR_MMAP", "SQLITE_IOERR_NOMEM",
			"SQLITE_IOERR_RDLOCK", "SQLITE_IOERR_READ", "SQLITE_IOERR_ROLLBACK_ATOMIC", "SQLITE_IOERR_SEEK",
			"SQLITE_IOERR_SHMLOCK", "SQLITE_IOERR_SHMMAP", "SQLITE_IOERR_SHMOPEN", "SQLITE_IOERR_SHMSIZE",
			"SQLITE_IOERR_SHORT_READ", "SQLITE_IOERR_TRUNCATE", "SQLITE_IOERR_UNLOCK", "SQLITE_IOERR_VNODE", "SQLITE_IOERR_WRITE",
			"SQLITE_CORRUPT", "SQLITE_CORRUPT_INDEX", "SQLITE_CORRUPT_SEQUENCE", "SQLITE_CORRUPT_VTAB",
			"SQLITE_NOTFOUND", "SQLITE_FULL", "SQLITE_CANTOPEN", "SQLITE_CANTOPEN_CONVPATH",
			"SQLITE_CANTOPEN_DIRTYWAL", "SQLITE_CANTOPEN_FULLPATH", "SQLITE_CANTOPEN_ISDIR",
			"SQLITE_CANTOPEN_NOTEMPDIR", "SQLITE_CANTOPEN_SYMLINK",
			"SQLITE_PROTOCOL", "SQLITE_EMPTY", "SQLITE_SCHEMA", "SQLITE_TOOBIG",
			"SQLITE_CONSTRAINT", "SQLITE_CONSTRAINT_CHECK", "SQLITE_CONSTRAINT_COMMITHOOK",
			"SQLITE_CONSTRAINT_FOREIGNKEY", "SQLITE_CONSTRAINT_FUNCTION", "SQLITE_CONSTRAINT_NOTNULL",
			"SQLITE_CONSTRAINT_PINNED", "SQLITE_CONSTRAINT_PRIMARYKEY", "SQLITE_CONSTRAINT_ROWID",
			"SQLITE_CONSTRAINT_TRIGGER", "SQLITE_CONSTRAINT_UNIQUE", "SQLITE_CONSTRAINT_VTAB",
			"SQLITE_MISMATCH", "SQLITE_MISUSE", "SQLITE_NOLFS", "SQLITE_AUTH", "SQLITE_AUTH_USER",
			"SQLITE_FORMAT", "SQLITE_RANGE", "SQLITE_NOTADB",
			"SQLITE_NOTICE", "SQLITE_NOTICE_RECOVER_ROLLBACK", "SQLITE_NOTICE_RECOVER_WAL",
			"SQLITE_WARNING", "SQLITE_WARNING_AUTOINDEX", "SQLITE_ROW", "SQLITE_DONE",
			"SQLITE_DENY", "SQLITE_IGNORE",
			"SQLITE_CREATE_INDEX", "SQLITE_CREATE_TABLE", "SQLITE_CREATE_TEMP_INDEX", "SQLITE_CREATE_TEMP_TABLE",
			"SQLITE_CREATE_TEMP_TRIGGER", "SQLITE_CREATE_TEMP_VIEW", "SQLITE_CREATE_TRIGGER", "SQLITE_CREATE_VIEW",
			"SQLITE_CREATE_VTABLE", "SQLITE_DELETE", "SQLITE_DROP_INDEX", "SQLITE_DROP_TABLE",
			"SQLITE_DROP_TEMP_INDEX", "SQLITE_DROP_TEMP_TABLE", "SQLITE_DROP_TEMP_TRIGGER", "SQLITE_DROP_TEMP_VIEW",
			"SQLITE_DROP_TRIGGER", "SQLITE_DROP_VIEW", "SQLITE_DROP_VTABLE", "SQLITE_INSERT",
			"SQLITE_PRAGMA", "SQLITE_READ", "SQLITE_SELECT", "SQLITE_TRANSACTION", "SQLITE_UPDATE",
			"SQLITE_ATTACH", "SQLITE_DETACH", "SQLITE_ALTER_TABLE", "SQLITE_REINDEX", "SQLITE_ANALYZE",
			"SQLITE_FUNCTION", "SQLITE_SAVEPOINT", "SQLITE_RECURSIVE",
			"SQLITE_LIMIT_LENGTH", "SQLITE_LIMIT_SQL_LENGTH", "SQLITE_LIMIT_COLUMN",
			"SQLITE_LIMIT_EXPR_DEPTH", "SQLITE_LIMIT_COMPOUND_SELECT", "SQLITE_LIMIT_VDBE_OP",
			"SQLITE_LIMIT_FUNCTION_ARG", "SQLITE_LIMIT_ATTACHED", "SQLITE_LIMIT_LIKE_PATTERN_LENGTH",
			"SQLITE_LIMIT_VARIABLE_NUMBER", "SQLITE_LIMIT_TRIGGER_DEPTH", "SQLITE_LIMIT_WORKER_THREADS",
			"SQLITE_DBCONFIG_DEFENSIVE", "SQLITE_DBCONFIG_DQS_DDL", "SQLITE_DBCONFIG_DQS_DML",
			"SQLITE_DBCONFIG_ENABLE_FKEY", "SQLITE_DBCONFIG_ENABLE_FTS3_TOKENIZER", "SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION",
			"SQLITE_DBCONFIG_ENABLE_QPSG", "SQLITE_DBCONFIG_ENABLE_TRIGGER", "SQLITE_DBCONFIG_ENABLE_VIEW",
			"SQLITE_DBCONFIG_LEGACY_ALTER_TABLE", "SQLITE_DBCONFIG_LEGACY_FILE_FORMAT", "SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE",
			"SQLITE_DBCONFIG_RESET_DATABASE", "SQLITE_DBCONFIG_TRIGGER_EQP", "SQLITE_DBCONFIG_TRUSTED_SCHEMA",
			"SQLITE_DBCONFIG_WRITABLE_SCHEMA",
		},
		methods = []string{
			"autocommit", "backup", "blobopen", "close", "commit",
			"create_aggregate", "create_collation", "create_function", "create_window_function",
			"cursor", "deserialize", "enable_load_extension",
			"execute", "executemany", "executescript",
			"getconfig", "getlimit", "in_transaction", "interrupt", "isolation_level",
			"iterdump", "load_extension", "rollback", "row_factory", "serialize",
			"set_authorizer", "set_progress_handler", "set_trace_callback",
			"setconfig", "setlimit", "text_factory", "total_changes",
			"arraysize", "connection", "description", "fetchall", "fetchmany", "fetchone",
			"lastrowid", "rowcount", "setinputsizes", "setoutputsize",
			"keys", "sqlite_errorcode", "sqlite_errorname",
			"Error", "Warning", "InterfaceError", "DatabaseError", "DataError",
			"OperationalError", "IntegrityError", "InternalError", "ProgrammingError", "NotSupportedError",
		},
	},
	{
		name = "pyexpat",
		exports = []string{
			"EXPAT_VERSION", "ErrorString", "ExpatError", "ParserCreate", "XMLParserType",
			"XML_PARAM_ENTITY_PARSING_ALWAYS", "XML_PARAM_ENTITY_PARSING_NEVER", "XML_PARAM_ENTITY_PARSING_UNLESS_STANDALONE",
			"error", "errors", "features", "model", "native_encoding", "version_info",
		},
		methods = []string{
			"AttlistDeclHandler", "CharacterDataHandler", "CommentHandler",
			"CurrentByteIndex", "CurrentColumnNumber", "CurrentLineNumber",
			"DefaultHandler", "DefaultHandlerExpand", "ElementDeclHandler",
			"EndCdataSectionHandler", "EndDoctypeDeclHandler", "EndElementHandler",
			"EndNamespaceDeclHandler", "EntityDeclHandler",
			"ErrorByteIndex", "ErrorCode", "ErrorColumnNumber", "ErrorLineNumber",
			"ExternalEntityParserCreate", "ExternalEntityRefHandler",
			"GetBase", "GetInputContext", "GetReparseDeferralEnabled",
			"NotStandaloneHandler", "NotationDeclHandler", "Parse", "ParseFile",
			"ProcessingInstructionHandler",
			"SetAllocTrackerActivationThreshold", "SetAllocTrackerMaximumAmplification",
			"SetBase", "SetBillionLaughsAttackProtectionActivationThreshold",
			"SetBillionLaughsAttackProtectionMaximumAmplification",
			"SetParamEntityParsing", "SetReparseDeferralEnabled",
			"SkippedEntityHandler", "StartCdataSectionHandler", "StartDoctypeDeclHandler",
			"StartElementHandler", "StartNamespaceDeclHandler",
			"UnparsedEntityDeclHandler", "UseForeignDTD", "XmlDeclHandler",
			"buffer_size", "buffer_text", "buffer_used", "intern",
			"namespace_prefixes", "namespace_separator", "ordered_attributes", "specified_attributes",
			"code", "lineno", "offset", "codes", "messages",
		},
	},
	{
		name = "zlib",
		exports = []string{
			"DEFLATED", "DEF_BUF_SIZE", "DEF_MEM_LEVEL", "MAX_WBITS",
			"ZLIB_RUNTIME_VERSION", "ZLIB_VERSION",
			"Z_BEST_COMPRESSION", "Z_BEST_SPEED", "Z_BLOCK", "Z_DEFAULT_COMPRESSION",
			"Z_DEFAULT_STRATEGY", "Z_FILTERED", "Z_FINISH", "Z_FIXED", "Z_FULL_FLUSH",
			"Z_HUFFMAN_ONLY", "Z_NO_COMPRESSION", "Z_NO_FLUSH", "Z_PARTIAL_FLUSH",
			"Z_RLE", "Z_SYNC_FLUSH", "Z_TREES",
			"adler32", "adler32_combine", "compress", "compressobj",
			"crc32", "crc32_combine", "decompress", "decompressobj", "error",
		},
		methods = []string{
			"compress", "flush", "copy", "decompress",
			"unused_data", "unconsumed_tail", "eof", "needs_input",
		},
		hidden = []string{"_ZlibDecompressor", "__doc__"},
	},
	{
		name = "_bz2",
		exports = []string{"BZ2Compressor", "BZ2Decompressor"},
		methods = []string{"compress", "flush", "decompress", "eof", "needs_input", "unused_data"},
		hidden = []string{"__doc__"},
	},
	{
		name = "_lzma",
		exports = []string{
			"CHECK_CRC32", "CHECK_CRC64", "CHECK_ID_MAX", "CHECK_NONE", "CHECK_SHA256", "CHECK_UNKNOWN",
			"FILTER_ARM", "FILTER_ARMTHUMB", "FILTER_DELTA", "FILTER_IA64",
			"FILTER_LZMA1", "FILTER_LZMA2", "FILTER_POWERPC", "FILTER_SPARC", "FILTER_X86",
			"FORMAT_ALONE", "FORMAT_AUTO", "FORMAT_RAW", "FORMAT_XZ",
			"LZMACompressor", "LZMADecompressor", "LZMAError",
			"MF_BT2", "MF_BT3", "MF_BT4", "MF_HC3", "MF_HC4",
			"MODE_FAST", "MODE_NORMAL",
			"PRESET_DEFAULT", "PRESET_EXTREME",
			"is_check_supported",
		},
		methods = []string{"compress", "flush", "decompress", "check", "eof", "needs_input", "unused_data"},
		hidden = []string{"_encode_filter_properties", "_decode_filter_properties", "__doc__"},
	},
	{
		name = "_ssl",
		exports = []string{
			"OPENSSL_VERSION", "OPENSSL_VERSION_NUMBER", "OPENSSL_VERSION_INFO",
			"SSLError", "SSLZeroReturnError", "SSLWantReadError", "SSLWantWriteError",
			"SSLSyscallError", "SSLEOFError", "SSLCertVerificationError",
			"MemoryBIO", "SSLSession", "Certificate",
			"txt2obj", "nid2obj", "get_default_verify_paths",
			"RAND_bytes", "RAND_status", "RAND_add", "get_sigalgs",
			"HAS_SNI", "HAS_ECDH", "HAS_NPN", "HAS_ALPN", "HAS_SSLv2", "HAS_SSLv3",
			"HAS_TLSv1", "HAS_TLSv1_1", "HAS_TLSv1_2", "HAS_TLSv1_3",
			"HAS_PSK", "HAS_PSK_TLS13", "HAS_PHA", "HAS_TLS_UNIQUE",
			"CERT_NONE", "CERT_OPTIONAL", "CERT_REQUIRED",
			"PROTOCOL_TLS", "PROTOCOL_SSLv23", "PROTOCOL_TLS_CLIENT", "PROTOCOL_TLS_SERVER",
			"PROTO_MINIMUM_SUPPORTED", "PROTO_MAXIMUM_SUPPORTED",
			"PROTO_SSLv3", "PROTO_TLSv1", "PROTO_TLSv1_1", "PROTO_TLSv1_2", "PROTO_TLSv1_3",
			"OP_ALL", "OP_NO_SSLv2", "OP_NO_SSLv3", "OP_NO_TLSv1", "OP_NO_TLSv1_1",
			"OP_NO_TLSv1_2", "OP_NO_TLSv1_3", "OP_CIPHER_SERVER_PREFERENCE",
			"OP_SINGLE_DH_USE", "OP_SINGLE_ECDH_USE", "OP_NO_COMPRESSION",
			"OP_NO_TICKET", "OP_NO_RENEGOTIATION", "OP_ENABLE_MIDDLEBOX_COMPAT",
			"OP_IGNORE_UNEXPECTED_EOF", "OP_LEGACY_SERVER_CONNECT", "OP_ENABLE_KTLS",
			"VERIFY_DEFAULT", "VERIFY_CRL_CHECK_LEAF", "VERIFY_CRL_CHECK_CHAIN",
			"VERIFY_X509_STRICT", "VERIFY_X509_TRUSTED_FIRST",
			"VERIFY_ALLOW_PROXY_CERTS", "VERIFY_X509_PARTIAL_CHAIN",
			"HOSTFLAG_ALWAYS_CHECK_SUBJECT", "HOSTFLAG_NO_WILDCARDS",
			"HOSTFLAG_NO_PARTIAL_WILDCARDS", "HOSTFLAG_MULTI_LABEL_WILDCARDS",
			"HOSTFLAG_SINGLE_LABEL_SUBDOMAINS", "HOSTFLAG_NEVER_CHECK_SUBJECT",
			"ENCODING_PEM", "ENCODING_DER",
			"SSL_ERROR_SSL", "SSL_ERROR_WANT_READ", "SSL_ERROR_WANT_WRITE",
			"SSL_ERROR_WANT_X509_LOOKUP", "SSL_ERROR_SYSCALL", "SSL_ERROR_ZERO_RETURN",
			"SSL_ERROR_WANT_CONNECT", "SSL_ERROR_EOF", "SSL_ERROR_INVALID_ERROR_CODE",
			"ALERT_DESCRIPTION_CLOSE_NOTIFY", "ALERT_DESCRIPTION_UNEXPECTED_MESSAGE",
			"ALERT_DESCRIPTION_BAD_RECORD_MAC", "ALERT_DESCRIPTION_RECORD_OVERFLOW",
			"ALERT_DESCRIPTION_DECOMPRESSION_FAILURE", "ALERT_DESCRIPTION_HANDSHAKE_FAILURE",
			"ALERT_DESCRIPTION_BAD_CERTIFICATE", "ALERT_DESCRIPTION_UNSUPPORTED_CERTIFICATE",
			"ALERT_DESCRIPTION_CERTIFICATE_REVOKED", "ALERT_DESCRIPTION_CERTIFICATE_EXPIRED",
			"ALERT_DESCRIPTION_CERTIFICATE_UNKNOWN", "ALERT_DESCRIPTION_ILLEGAL_PARAMETER",
			"ALERT_DESCRIPTION_UNKNOWN_CA", "ALERT_DESCRIPTION_ACCESS_DENIED",
			"ALERT_DESCRIPTION_DECODE_ERROR", "ALERT_DESCRIPTION_DECRYPT_ERROR",
			"ALERT_DESCRIPTION_PROTOCOL_VERSION", "ALERT_DESCRIPTION_INSUFFICIENT_SECURITY",
			"ALERT_DESCRIPTION_INTERNAL_ERROR", "ALERT_DESCRIPTION_USER_CANCELLED",
			"ALERT_DESCRIPTION_NO_RENEGOTIATION", "ALERT_DESCRIPTION_UNSUPPORTED_EXTENSION",
			"ALERT_DESCRIPTION_CERTIFICATE_UNOBTAINABLE", "ALERT_DESCRIPTION_UNRECOGNIZED_NAME",
			"ALERT_DESCRIPTION_BAD_CERTIFICATE_STATUS_RESPONSE",
			"ALERT_DESCRIPTION_BAD_CERTIFICATE_HASH_VALUE",
			"ALERT_DESCRIPTION_UNKNOWN_PSK_IDENTITY",
		},
		methods = []string{
			"load_cert_chain", "load_verify_locations", "set_default_verify_paths",
			"set_ciphers", "set_ciphersuites", "_set_alpn_protocols",
			"_wrap_socket", "_wrap_bio", "get_ciphers", "cert_store_stats",
			"get_ca_certs", "session_stats", "set_ecdh_curve", "set_groups",
			"set_client_sigalgs", "set_server_sigalgs", "load_dh_params",
			"protocol", "verify_mode", "check_hostname", "options", "verify_flags",
			"minimum_version", "maximum_version", "_host_flags", "sni_callback",
			"_msg_callback", "keylog_filename", "post_handshake_auth",
			"num_tickets", "security_level",
			"do_handshake", "read", "write", "shutdown", "pending", "version",
			"cipher", "shared_ciphers", "selected_alpn_protocol", "compression",
			"getpeercert", "get_verified_chain", "get_unverified_chain",
			"get_channel_binding", "group", "client_sigalg", "server_sigalg",
			"verify_client_post_handshake", "uses_ktls_for_recv", "uses_ktls_for_send",
			"context", "owner", "server_side", "server_hostname", "session", "session_reused",
			"eof", "write_eof", "id", "time", "timeout", "ticket_lifetime_hint", "has_ticket",
			"public_bytes", "get_info", "library", "reason", "verify_code", "verify_message",
		},
		hidden = []string{"_SSLContext", "_SSLSocket", "_DEFAULT_CIPHERS", "_OPENSSL_API_VERSION", "_test_decode_cert", "__doc__"},
	},
	{
		name = "_hashlib",
		exports = []string{
			"HASH", "HASHXOF", "HMAC", "UnsupportedDigestmodError", "new",
			"openssl_md5", "openssl_sha1", "openssl_sha224", "openssl_sha256",
			"openssl_sha384", "openssl_sha512", "openssl_sha3_224", "openssl_sha3_256",
			"openssl_sha3_384", "openssl_sha3_512", "openssl_shake_128", "openssl_shake_256",
			"openssl_md_meth_names", "pbkdf2_hmac", "scrypt",
			"hmac_new", "hmac_digest", "compare_digest", "get_fips_mode",
		},
		methods = []string{"update", "digest", "hexdigest", "copy", "name", "digest_size", "block_size"},
		hidden = []string{"_GIL_MINSIZE", "__doc__"},
	},
	{
		name = "_scproxy",
		exports = []string{},
		hidden = []string{"_get_proxy_settings", "_get_proxies", "__doc__"},
	},
	{
		name = "_functools",
		exports = []string{"partial", "reduce", "cmp_to_key", "_lru_cache_wrapper", "Placeholder", "_PlaceholderType"},
		methods = []string{"cache_info", "cache_clear", "cache_parameters", "func", "args", "keywords", "obj"},
		hidden = []string{"__doc__"},
	},
}

// A native class a program class may derive from: the C descriptor and the C struct whose bytes follow rt_obj in an instance.
Native_Base :: struct {
	module:   string,
	name:     string,
	c_class:  string,
	c_struct: string,
}

NATIVE_BASES := [?]Native_Base {
	{module = "_random", name = "Random", c_class = "rt_nc__random_Random", c_struct = "rt_random_obj"},
	{module = "_io", name = "_IOBase", c_class = "rt_nc__io__IOBase", c_struct = ""},
	{module = "_io", name = "_RawIOBase", c_class = "rt_nc__io__RawIOBase", c_struct = ""},
	{module = "_io", name = "_BufferedIOBase", c_class = "rt_nc__io__BufferedIOBase", c_struct = ""},
	{module = "_io", name = "_TextIOBase", c_class = "rt_nc__io__TextIOBase", c_struct = ""},
	{module = "_thread", name = "_local", c_class = "rt_nc_thread_local", c_struct = ""},
	{module = "_collections", name = "deque", c_class = "rt_nc__collections_deque", c_struct = ""},
	{module = "_collections", name = "defaultdict", c_class = "rt_nc__collections_defaultdict", c_struct = ""},
	{module = "_ast", name = "AST", c_class = "rt_nc__ast_AST", c_struct = ""},
	{module = "_socket", name = "socket", c_class = "rt_nc__socket_socket", c_struct = "rt_socket_obj"},
	{module = "_ssl", name = "_SSLContext", c_class = "rt_nc__ssl__SSLContext", c_struct = "rt_ssl_ctx_obj"},
	{module = "_functools", name = "partial", c_class = "rt_nc__functools_partial", c_struct = "rt_partial_obj"},
}

native_hidden:  map[u32]u32 // hidden alias name -> interned module name (made by native_desugar_imports, installed again every checker round)
native_aliases: map[u32]u32 // the name bound by a top-level `import m [as x]` of a native core -> interned module name; known before the checker runs
native_used:    bool        // the program imports a native core
native_sys_used: bool       // the program has `import sys` (sys is native for everything but argv: see ck_sys_attr)
native_thread_used: bool    // the program imports `_thread` (may spawn OS threads)

// The attributes of `sys` that runtime/rt_core_sys.inc provides (the ones the import closure of Lib/random.py reads); sys.argv is the compiler's own.
SYS_NATIVE_ATTRS := [?]string {
	"builtin_module_names", "platform", "byteorder", "maxsize", "maxunicode", "hexversion", "getfilesystemencoding", "getfilesystemencodeerrors",
	"audit", "_get_cpu_count_config", "_getframe", "_getframemodulename", "intern", "getsizeof", "warnoptions",
	"get_int_max_str_digits", "implementation", "modules", "stdin", "stdout", "stderr", "__stdin__", "__stdout__", "__stderr__",
	"getrecursionlimit", "setrecursionlimit",
	"excepthook", "__excepthook__", "displayhook", "__displayhook__", "exc_info", "exception", "exit", "version_info", "abiflags", "int_info", "hash_info", "float_info", "flags", "__dict__",
	"prefix", "base_prefix", "exec_prefix", "base_exec_prefix", "executable",
	"settrace", "gettrace", "setprofile", "getprofile", "_settraceallthreads", "_setprofileallthreads",
	"get_asyncgen_hooks", "set_asyncgen_hooks", "is_finalizing",
	"meta_path", "path", "path_hooks", "path_importer_cache", "dont_write_bytecode", "pycache_prefix", "_stdlib_dir",
	"_xoptions", "_framework", "_home", "platlibdir", "monitoring",
}

// The attribute names of the objects sys hands out (sys.implementation.name, sys._getframe().f_locals): known attribute names for a Value receiver.
SYS_VALUE_ATTRS := [?]string{
	"name", "cache_tag", "hexversion", "_multiarch", "f_locals", "f_globals", "firstiter", "finalizer",
	"n_fields", "n_sequence_fields", "n_unnamed_fields",
	"read", "read1", "readall", "readinto", "readinto1", "peek", "readline", "readlines",
	"write", "writelines", "flush", "seek", "tell", "truncate", "close", "detach",
	"fileno", "isatty", "readable", "writable", "seekable", "getvalue", "getbuffer",
	"reconfigure", "closed", "closefd", "mode", "raw", "buffer", "encoding", "errors",
	"newlines", "line_buffering", "write_through",
	"events", "NO_EVENTS", "PY_START", "PY_RESUME", "PY_RETURN", "PY_YIELD", "CALL", "LINE", "INSTRUCTION",
	"JUMP", "BRANCH_LEFT", "BRANCH_RIGHT", "STOP_ITERATION", "RAISE", "EXCEPTION_HANDLED", "PY_UNWIND",
	"PY_THROW", "RERAISE", "C_RETURN", "C_RAISE", "BRANCH",
	"DEBUGGER_ID", "COVERAGE_ID", "PROFILER_ID", "OPTIMIZER_ID", "DISABLE", "MISSING",
	"get_tool", "use_tool_id", "clear_tool_id", "free_tool_id", "get_events", "set_events", "get_local_events", "set_local_events", "register_callback", "restart_events",
}

CODE_VALUE_ATTRS := [?]string{
	"co_filename", "co_name", "co_qualname", "co_firstlineno",
	"co_argcount", "co_posonlyargcount", "co_kwonlyargcount", "co_nlocals",
	"co_flags", "co_code", "co_consts", "co_varnames", "co_names", "co_freevars", "co_cellvars",
	"gi_running", "gi_suspended", "gi_state", "gi_frame", "gi_code", "gi_yieldfrom",
	"cr_running", "cr_suspended", "cr_state", "cr_frame", "cr_code", "cr_await", "cr_origin",
	"ag_running", "ag_suspended", "ag_state", "ag_frame", "ag_code", "ag_await",
	"f_code", "f_lasti", "f_lineno", "f_back", "f_locals", "f_globals",
	"__await__", "__aiter__", "__anext__", "asend", "athrow", "aclose", "send", "throw", "close",
}

native_sys_has :: proc(name: string) -> bool {
	for a in SYS_NATIVE_ATTRS {
		if a == name {
			return true
		}
	}
	return false
}

native_find :: proc(name: string) -> int {

	for m, i in NATIVE_MODULES {
		if m.name == name {
			return i
		}
	}
	return -1
}

native_sys_list :: proc() -> string {
	text := ""
	for a, i in SYS_NATIVE_ATTRS {
		text = fmt.tprintf("%s%s%s", text, ", " if i > 0 else "", a)
	}
	return text
}

native_module_known :: proc(name: string) -> bool {
	return native_find(name) >= 0
}

native_hidden_alias :: proc(module_id: u32) -> u32 {
	hid := intern(fmt.tprintf("__canopy_native_%s", intern_get(module_id)))
	if native_hidden == nil {
		native_hidden = make(map[u32]u32)
	}
	native_hidden[hid] = module_id
	native_used = true
	if intern_get(module_id) == "_thread" {
		native_thread_used = true
	}
	return hid
}

// `import m [as x]` of a native core, in the checker's import pass.
native_import :: proc(pos: u32, module_id: u32, alias: u32) {
	bound := alias if alias != 0 else module_id
	native_used = true
	if intern_get(module_id) == "_thread" {
		native_thread_used = true
	}
	if old, exists := ck_mod_aliases[bound]; exists {
		if old.kind != .Native || old.native != module_id {
			fatal(pos, "cannot import '%s' as '%s': that name is already an imported module", intern_get(module_id), intern_get(bound))
		}
		return
	}
	ck_check_reserved(bound, pos, "import")
	ck_mod_aliases[bound] = Ck_Mod_Alias{kind = .Native, pos = pos, native = module_id}
}

// The aliases that native_desugar_imports made are module aliases like the others; ck_imports_reset clears them every round.
native_install_hidden :: proc() {
	for hid, module_id in native_hidden {
		ck_mod_aliases[hid] = Ck_Mod_Alias{kind = .Native, pos = 0, native = module_id}
	}
}

native_make_assign :: proc(pos: u32, bound: u32, hid: u32, attr: u32, is_star := false) -> u32 {
	target := node_add(Node{kind = .Name, pos = pos, a = bound})
	obj := node_add(Node{kind = .Name, pos = pos, a = hid})
	value := node_add(Node{kind = .Attribute, pos = pos, a = obj, b = attr, e = 2 if is_star else 0})
	return node_add(Node{kind = .Assign, pos = pos, a = target, b = value})
}

native_desugar_imports :: proc() {
	if native_aliases == nil {
		native_aliases = make(map[u32]u32)
	}
	for stmt in list_get(nodes[module_root].a) {
		nd := nodes[stmt]
		if nd.kind == .Import {
			words := list_get(nd.a)
			for i := 0; i + 1 < len(words); i += 2 {
				if intern_get(words[i]) == "sys" {
					native_sys_used = true
				}
				if native_module_known(intern_get(words[i])) {
					native_aliases[words[i + 1] if words[i + 1] != 0 else words[i]] = words[i]
					native_used = true
					if intern_get(words[i]) == "_thread" {
						native_thread_used = true
					}
				}
			}
		}
	}
	if block, changed := native_desugar_block(nodes[module_root].a); changed {
		nodes[module_root].a = block
	}
}

// The statements of one block: a `from m import ...` of a native core becomes assignments (in place, so that a `try: from posix import _exit /
// except ImportError:` around it still catches the ImportError of rt_native_import_name); the blocks of if / while / for / try are done too.
native_desugar_block :: proc(block: u32) -> (u32, bool) {
	stmts := list_get(block)
	changed := false
	out := make([dynamic]u32, 0, len(stmts) + 8, context.temp_allocator)
	for stmt in stmts {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Import_From:
			idx := native_find(intern_get(nd.a)) if nd.b == 0 && nd.a != 0 else -1
			if idx >= 0 {
				changed = true
				hid := native_hidden_alias(nd.a)
				if nd.d == 1 {
					for text in NATIVE_MODULES[idx].exports {
						id := intern(text)
						append(&out, native_make_assign(nd.pos, id, hid, id, true))
					}
					continue
				}
				names := list_get(nd.c)
				from_star := nd.d == 2
				for i := 0; i + 1 < len(names); i += 2 {
					bound := names[i + 1] if names[i + 1] != 0 else names[i]
					append(&out, native_make_assign(nd.pos, bound, hid, names[i], from_star))
				}
				continue
			}
		case .If:
			if inner, inner_changed := native_desugar_block(nd.b); inner_changed {
				nodes[stmt].b = inner
			}
			if inner, inner_changed := native_desugar_block(nd.c); inner_changed {
				nodes[stmt].c = inner
			}
		case .While:
			if inner, inner_changed := native_desugar_block(nd.b); inner_changed {
				nodes[stmt].b = inner
			}
		case .For:
			if inner, inner_changed := native_desugar_block(nd.c); inner_changed {
				nodes[stmt].c = inner
			}
		case .Try:
			if inner, inner_changed := native_desugar_block(nd.a); inner_changed {
				nodes[stmt].a = inner
			}
			for h in list_get(nd.b) {
				if inner, inner_changed := native_desugar_block(nodes[h].c); inner_changed {
					nodes[h].c = inner
				}
			}
			if inner, inner_changed := native_desugar_block(nd.c); inner_changed {
				nodes[stmt].c = inner
			}
			if inner, inner_changed := native_desugar_block(nd.d); inner_changed {
				nodes[stmt].d = inner
			}
		}
		append(&out, stmt)
	}
	if changed {
		return list_add(out[:]), true
	}
	return block, false
}

// The method names of the native classes become known attribute names (see ck_is_user_name): `rng.random()` on a value compiles.
native_register_attr_names :: proc() {
	for text in CODE_VALUE_ATTRS {
		ck_attr_names[intern(text)] = true
	}
	if native_sys_used || "open" in intern_map {
		for text in SYS_VALUE_ATTRS {
			ck_attr_names[intern(text)] = true
		}
	}
	if !native_used {
		return
	}
	for m in NATIVE_MODULES {
		for text in m.methods {
			ck_attr_names[intern(text)] = true
		}
	}
}

// A base class written as `m.K` with m a native alias: its class base, or false when the base is not of that form.
native_class_base :: proc(bn: u32) -> (Class_Base, bool) {
	nd := nodes[bn]
	if nd.kind != .Attribute {
		return {}, false
	}
	if nodes[nd.a].kind != .Name {
		return {}, false
	}
	module_id, found := native_aliases[nodes[nd.a].a]
	if !found {
		return {}, false
	}
	module_text := intern_get(module_id)
	attr_text := intern_get(nd.b)
	for nb in NATIVE_BASES {
		if nb.module == module_text && nb.name == attr_text {
			return Class_Base{cid = -1, name = intern(nb.c_class), native = true}, true
		}
	}
	fatal(nd.pos, "unsupported base class '%s.%s': the native classes that can be base classes are %s", module_text, attr_text, native_base_list())
}

native_base_list :: proc() -> string {
	text := ""
	for nb, i in NATIVE_BASES {
		text = fmt.tprintf("%s%s%s.%s", text, ", " if i > 0 else "", nb.module, nb.name)
	}
	return text
}

// The C struct of the native class that a class derives from (directly or through its base classes), "" when there is none.
native_struct_of :: proc(cid: int) -> string {
	for b in classes[cid].bases {
		if b.native {
			for nb in NATIVE_BASES {
				if intern(nb.c_class) == b.name {
					return nb.c_struct
				}
			}
		} else if b.cid >= 0 {
			if found := native_struct_of(b.cid); found != "" {
				return found
			}
		}
	}
	return ""
}
