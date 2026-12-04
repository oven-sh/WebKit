#pragma once

// #x{...} has a color. #P is the name of the program.
constexpr const char* usageLine = R"usage(#h{usage:} #P [#S{option}] #S{...} [#S{-c} #B{cmd} | #S{-m} #B{mod} | #S{file} | #S{-}] [#S{arg}] #S{...}
)usage";
constexpr const char* usageOfOptions = R"usage(#h{Options (and corresponding environment variables):}
#s{-b}     : issue warnings about converting bytes/bytearray to str and comparing
         bytes/bytearray with str or bytes with int. (#S{-bb}: issue errors)
         deprecated since 3.15 and will become no-op in 3.17.
#s{-B}     : don't write .pyc files on import; also #e{PYTHONDONTWRITEBYTECODE}#B{=x}
#s{-c} #b{cmd} : program passed in as string (terminates option list)
#s{-d}     : turn on parser debugging output (for experts only, only works on
         debug builds); also #e{PYTHONDEBUG}#B{=x}
#s{-E}     : ignore #e{PYTHON*} environment variables (such as #e{PYTHONPATH})
#s{-h}     : print this help message and exit (also #S{-?} or #e{--help})
#s{-i}     : inspect interactively after running script; forces a prompt even
         if stdin does not appear to be a terminal; also #e{PYTHONINSPECT}#B{=x}
#s{-I}     : isolate Python from the user's environment (implies #S{-E}, #S{-P} and #S{-s})
#s{-m} #b{mod} : run library module as a script (terminates option list)
#s{-O}     : remove assert and __debug__-dependent statements; add .opt-1 before
         .pyc extension; also #e{PYTHONOPTIMIZE}#B{=x}
#s{-OO}    : do #S{-O} changes and also discard docstrings; add .opt-2 before
         .pyc extension
#s{-P}     : don't prepend a potentially unsafe path to sys.path; also
         #e{PYTHONSAFEPATH}
#s{-q}     : don't print version and copyright messages on interactive startup
#s{-s}     : don't add user site directory to sys.path; also #e{PYTHONNOUSERSITE}#B{=x}
#s{-S}     : don't imply 'import site' on initialization
#s{-u}     : force the stdout and stderr streams to be unbuffered;
         this option has no effect on stdin; also #e{PYTHONUNBUFFERED}#B{=x}
#s{-v}     : verbose (trace import statements); also #e{PYTHONVERBOSE}#B{=x}
         can be supplied multiple times to increase verbosity
#s{-V}     : print the Python version number and exit (also #e{--version})
         when given twice, print more information about the build
#s{-W} #b{arg} : warning control; #B{arg} is action:message:category:module:lineno
         also #e{PYTHONWARNINGS}#B{=arg}
#s{-x}     : skip first line of source, allowing use of non-Unix forms of #!cmd
#s{-X} #b{opt} : set implementation-specific option
#L{--check-hash-based-pycs} #b{always|default|never}:
         control how Python invalidates hash-based .pyc files
#L{--help-env}: print help about Python environment variables and exit
#L{--help-xoptions}: print help about implementation-specific #S{-X} options and exit
#L{--help-all}: print complete help information and exit

#h{Arguments:}
#s{file}   : program read from script file
#s{-}      : program read from stdin (default; interactive mode if a tty)
#s{arg} #b{...}: arguments passed to program in sys.argv[1:]
)usage";
constexpr const char* usageOfEnvironment = R"usage(#h{Environment variables that change behavior:}
#E{PYTHONASYNCIODEBUG}: enable asyncio debug mode
#E{PYTHON_BASIC_REPL}: use the traditional parser-based REPL
#E{PYTHONBREAKPOINT}: if this variable is set to #B{0}, it disables the default
                  debugger.  It can be set to the callable of your debugger of
                  choice.
#E{PYTHONCASEOK}    : ignore case in 'import' statements (Windows)
#E{PYTHONCOERCECLOCALE}: if this variable is set to #B{0}, it disables the locale
                  coercion behavior.  Use #e{PYTHONCOERCECLOCALE}#B{=warn} to request
                  display of locale coercion and locale compatibility warnings
                  on stderr.
#E{PYTHON_COLORS}   : if this variable is set to #B{1}, the interpreter will colorize
                  various kinds of output.  Setting it to #B{0} deactivates
                  this behavior.
#E{PYTHONHASHSEED}  : if this variable is set to 'random', a random value is used
                  to seed the hashes of str and bytes objects.  It can also be
                  set to an integer in the range [0,4294967295] to get hash
                  values with a predictable seed.
#E{PYTHON_HISTORY}  : the location of a .python_history file.
#E{PYTHONHOME}      : alternate <prefix> directory (or <prefix>:<exec_prefix>).
                  The default module search path uses <prefix>/lib/pythonX.X.
#E{PYTHONIOENCODING}: encoding[:errors] used for stdin/stdout/stderr
#E{PYTHONMALLOC}    : set the Python memory allocators and/or install debug hooks
                  on Python memory allocators.  Use #e{PYTHONMALLOC}#B{=debug} to
                  install debug hooks.
#E{PYTHONMALLOCSTATS}: print memory allocator statistics
#E{PYTHONPATH}      : ':'-separated list of directories prefixed to the
                  default module search path.  The result is sys.path.
#E{PYTHONPLATLIBDIR}: override sys.platlibdir
#E{PYTHONSTARTUP}   : file executed on interactive startup (no default)
#E{PYTHONUSERBASE}  : defines the user base directory (site.USER_BASE)

#h{These variables have equivalent command-line options (see }#e{--help} for details):
#E{PYTHON_CONTEXT_AWARE_WARNINGS}: if true (#B{1}), enable thread-safe warnings
                  module behaviour (#S{-X} #e{context_aware_warnings})
#E{PYTHON_CPU_COUNT}: override the return value of os.cpu_count() (#S{-X} #e{cpu_count})
#E{PYTHONDEBUG}     : enable parser debug mode (#S{-d})
#E{PYTHONDEVMODE}   : enable Python Development Mode (#S{-X} #e{dev})
#E{PYTHONDONTWRITEBYTECODE}: don't write .pyc files (#S{-B})
#E{PYTHONFAULTHANDLER}: dump the Python traceback on fatal errors (#S{-X} #e{faulthandler})
#E{PYTHON_FROZEN_MODULES}: whether to use frozen modules; the default is "#B{on}"
                  for installed Python and "#B{off}" for a local build
                  (#S{-X} #e{frozen_modules})
#E{PYTHONINSPECT}   : inspect interactively after running script (#S{-i})
#E{PYTHONINTMAXSTRDIGITS}: limit the size of int<->str conversions;
                  0 disables the limit (#S{-X} #e{int_max_str_digits}#B{=N})
#E{PYTHON_LAZY_IMPORTS}: control global lazy imports (#S{-X} #e{lazy_imports})
#E{PYTHONNODEBUGRANGES}: don't include extra location information in code objects
                  (#S{-X} #e{no_debug_ranges})
#E{PYTHONNOUSERSITE}: disable user site directory (#S{-s})
#E{PYTHONOPTIMIZE}  : enable level 1 optimizations (#S{-O})
#E{PYTHON_PERF_JIT_SUPPORT}: enable Linux "perf" profiler support with JIT
                  (#S{-X} #e{perf_jit})
#E{PYTHONPERFSUPPORT}: support the Linux "perf" profiler (#S{-X} #e{perf})
#E{PYTHONPROFILEIMPORTTIME}: show how long each import takes (#S{-X} #e{importtime})
#E{PYTHONPYCACHEPREFIX}: root directory for bytecode cache (pyc) files
                  (#S{-X} #e{pycache_prefix})
#E{PYTHONSAFEPATH}  : don't prepend a potentially unsafe path to sys.path.
#E{PYTHON_THREAD_INHERIT_CONTEXT}: if true (#B{1}), threads inherit context vars
                  (#S{-X} #e{thread_inherit_context})
#E{PYTHONTRACEMALLOC}: trace Python memory allocations (#S{-X} #e{tracemalloc})
#E{PYTHONUNBUFFERED}: disable stdout/stderr buffering (#S{-u})
#E{PYTHONUTF8}      : control the UTF-8 mode (#S{-X} #e{utf8})
#E{PYTHONVERBOSE}   : trace import statements (#S{-v})
#E{PYTHONWARNDEFAULTENCODING}: enable opt-in EncodingWarning for 'encoding=None'
                  (#S{-X} #e{warn_default_encoding})
#E{PYTHONWARNINGS}  : warning control (#S{-W})
)usage";
constexpr const char* usageOfXOptions = R"usage(#h{The following implementation-specific options are available:}
#s{-X} #L{context_aware_warnings}#b{=[0|1]}: if true (#B{1}) then the warnings module will
         use a context variables; if false (#B{0}) then the warnings module will
         use module globals, which is not concurrent-safe; set to true for
         free-threaded builds and false otherwise; also
         #e{PYTHON_CONTEXT_AWARE_WARNINGS}
#s{-X} #L{cpu_count}#b{=N}: override the return value of os.cpu_count();
         #S{-X} #e{cpu_count}#B{=default} cancels overriding; also #e{PYTHON_CPU_COUNT}
#s{-X} #L{dev} : enable Python Development Mode; also #e{PYTHONDEVMODE}
#s{-X} #L{disable-remote-debug}: disable remote debugging; also #e{PYTHON_DISABLE_REMOTE_DEBUG}
#s{-X} #L{faulthandler}: dump the Python traceback on fatal errors;
         also #e{PYTHONFAULTHANDLER}
#s{-X} #L{frozen_modules}#b{=[on|off]}: whether to use frozen modules; the default is "#B{on}"
         for installed Python and "#B{off}" for a local build;
         also #e{PYTHON_FROZEN_MODULES}
#s{-X} #L{importtime}#b{[=2]}: show how long each import takes; use #S{-X} #e{importtime}#B{=2} to
         log imports of already-loaded modules; also #e{PYTHONPROFILEIMPORTTIME}
#s{-X} #L{int_max_str_digits}#b{=N}: limit the size of int<->str conversions;
         0 disables the limit; also #e{PYTHONINTMAXSTRDIGITS}
#s{-X} #L{lazy_imports}#b{=[all|normal]}: control global lazy imports;
         default is #B{normal}; also #e{PYTHON_LAZY_IMPORTS}
#s{-X} #L{no_debug_ranges}: don't include extra location information in code objects;
         also #e{PYTHONNODEBUGRANGES}
#s{-X} #L{pathconfig_warnings}#b{=[0|1]}: if true (#B{1}) then path configuration is allowed
         to log warnings into stderr; if false (#B{0}) suppress these warnings;
         set to true by default; also #e{PYTHON_PATHCONFIG_WARNINGS}
#s{-X} #L{perf}: support the Linux "perf" profiler; also #e{PYTHONPERFSUPPORT}#B{=1}
#s{-X} #L{perf_jit}: support the Linux "perf" profiler with DWARF support;
         also #e{PYTHON_PERF_JIT_SUPPORT}#B{=1}
#s{-X} #L{pycache_prefix}#b{=PATH}: write .pyc files to a parallel tree instead of to the
         code tree; also #e{PYTHONPYCACHEPREFIX}
#s{-X} #L{showrefcount}: output the total reference count and number of used
         memory blocks when the program finishes or after each statement in
         the interactive interpreter; only works on debug builds
#s{-X} #L{thread_inherit_context}#b{=[0|1]}: enable (#B{1}) or disable (#B{0}) threads inheriting
         context vars by default; enabled by default in the free-threaded
         build and disabled otherwise; also #e{PYTHON_THREAD_INHERIT_CONTEXT}
#s{-X} #L{tracemalloc}#b{[=N]}: trace Python memory allocations; N sets a traceback limit
         of #B{N} frames (default: #B{1}); also #e{PYTHONTRACEMALLOC}#B{=N}
#s{-X} #L{utf8}#b{[=0|1]}: enable (#B{1}) or disable (#B{0}) UTF-8 mode; also #e{PYTHONUTF8}
#s{-X} #L{warn_default_encoding}: enable opt-in EncodingWarning for 'encoding=None';
         also #e{PYTHONWARNDEFAULTENCODING}
)usage";
