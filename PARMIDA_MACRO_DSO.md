# ParmidaMacroDSO: upstream LLVM 15 and extensions in one source tree

This branch has one feature commit whose parent is `llvm-15-base`. Its enabled
implementation comes from `memprof-multi-dso` at a57f7a69ca9d, including the
initial custom runtime/PIE/build-ID changes, access-density fields, multi-DSO
processing, indexed display and symbol-name preservation. The original branches
are retained. This does not add SIGUSR2 dumping or a MemProf optimization pass.

## Selecting the implementation

The CMake option `ParmidaMacroDSO` defaults to ON. LLVM's root CMakeLists and
standalone compiler-rt both define the numeric C/C++ macro directory-wide:

- `-DParmidaMacroDSO=ON` selects `#if ParmidaMacroDSO` and defines the macro as 1.
- `-DParmidaMacroDSO=OFF` selects `#else` and defines the macro as 0.

CMake's ON/OFF option values and the compiler's 1/0 definitions serve different
roles. Defining the C++ macro alone does not set the CMake test feature. When
manually building these sources outside CMake, provide the same numeric macro
definition to every consumer, including tests and consumers of public headers.
An undefined C++ macro selects the upstream side of `#if`.

All replaced upstream C/C++ lines remain present in the source. Alternatives
wrap full functions where their control flow differs substantially, and whole
macro invocations where directives must not split an argument list. Turning the
macro OFF reconstructs the upstream code, rather than an approximation of it.
Added declarations, includes, fields, helper functions and unit tests are guarded
too. CMake-only extensions use `if(ParmidaMacroDSO)`. New lit tests require the
`parmida-macro-dso` capability so they are skipped in an upstream-mode build.

The format definitions in `compiler-rt/include/profile` and
`llvm/include/llvm/ProfileData` remain identical in each mode. Runtime, reader
and writer must be built with the same setting. Enabled mode retains raw version
3 and its custom fields; disabled mode restores the original version 1 layout.
This switch does not convert existing profiles between those formats. Existing
unmodified upstream tests may contain older fixtures; enabling the extensions
retains the fixture-compatibility limitations of memprof-multi-dso.

## One DSO still uses build IDs

Enabled mode always reads each supplied ELF build ID and matches it against the
raw dump's runtime mappings, even when exactly one `.so` is supplied. Only the
function-GUID policy depends on the number of images: one input retains legacy
name-only GUIDs; multiple inputs use the stable module ID to separate duplicate
names. The binary count never selects the upstream non-build-ID reader path.
The runtime regression and standalone runner check both libraries individually
as well as together, including names after merge -> show.

## Building manually

No LLVM build was run while preparing this branch. Use a separate build directory
for each mode so compiled objects and generated test configuration do not get
mixed. For the extended mode, run:

```sh
cmake -S /home/parmida/Desktop/tmpllvm/llvm-project/llvm \
  -B /home/parmida/Desktop/tmpllvm/build-parmida-dso-on -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD=X86 \
  -DLLVM_ENABLE_PROJECTS="clang;lld;compiler-rt" -DParmidaMacroDSO=ON
ninja -C /home/parmida/Desktop/tmpllvm/build-parmida-dso-on -j1 \
  clang lld llvm-profdata memprof
```

For upstream behavior, use the same commands with a fresh
`build-parmida-dso-off` directory and `-DParmidaMacroDSO=OFF`. For separately
configured compiler-rt or external runtime builds, explicitly forward the same
option to that CMake invocation; separate caches do not inherit a parent's
selection. The in-tree projects build above shares the option automatically.

After the enabled build, the standalone runner (PyYAML required) is:

```sh
python3 /home/parmida/Desktop/tmpllvm/llvm-project/utils/memprof/test-multiple-dsos.py \
  --tool-dir /home/parmida/Desktop/tmpllvm/build-parmida-dso-on/bin \
  --output-dir /tmp/parmida-dso-on-smoke
```

Source-only validation checks exact OFF reconstruction against llvm-15-base,
ON reconstruction against memprof-multi-dso (apart from added explanatory
comments and tests), balanced guards, synchronized shared format headers, and
CMake macro selection. These checks do not establish that both configurations
compile; manual build validation is still required. The pre-existing intermittent
allocator startup assertion remains unresolved and is not changed by these guards.
