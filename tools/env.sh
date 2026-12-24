# Source before any build or test command of this checkout:  source tools/env.sh
# Points the temp folders and the caches of the toolchain into this checkout's scratch/, so a build, a test
# run or a sanitizer run writes nothing to the system disk ($TMPDIR, /tmp, ~/Library/Caches, ~/.cache).
# Build trees go to scratch/build/<name> (README).
_kt_s="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)/scratch"
export TMPDIR="$_kt_s/tmp" TMP="$_kt_s/tmp" TEMP="$_kt_s/tmp"
export xcrun_db="$TMPDIR/xcrun_db"          # macOS compiler shims keep a cache in the system temp dir otherwise
export CCACHE_DIR="$_kt_s/ccache" CCACHE_TEMPDIR="$_kt_s/ccache/tmp"
export PYTHONPYCACHEPREFIX="$_kt_s/pycache"
# Sanitizer reports as files in scratch/san (the runtime appends .<pid>) instead of stderr.
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}log_path=$_kt_s/san/asan:abort_on_error=0"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}log_path=$_kt_s/san/ubsan"
export TSAN_OPTIONS="${TSAN_OPTIONS:+$TSAN_OPTIONS:}log_path=$_kt_s/san/tsan"
export LLVM_PROFILE_FILE="$_kt_s/prof/%p-%m.profraw"
mkdir -p "$TMPDIR" "$CCACHE_TEMPDIR" "$_kt_s/san" "$_kt_s/prof"
unset _kt_s
