#!/usr/bin/env bash
# Builds the third-party libraries reSIProcate needs, as STATIC libraries:
#   OpenSSL 3.5.0  -> TLS for reSIProcate (SIP over TLS, DTLS) — same pin
#                     as the eXosip workflow (proven on Android).
#   Opus 1.5.2     -> voice codec (EXTERNAL codec dependency: reSIProcate's
#                     media path is GStreamer, which is NOT built here; the
#                     AAR ships Opus so an app can do voice on top of the
#                     signalling + RTP plumbing).
# Feature-add libraries (all pinned, same versions as the BareSip v2 /
# Doubango AARs where they were proven):
#   webrtc-audio-processing 1.3 -> additive voice AEC (+ AGC via its API)
#   SpeexDSP 1.2.1              -> additive voice NS / VAD / resampler
#   SpanDSP 3.1.1               -> additive voice PLC + G.722 codec
#                                 (needs libtiff 4.7.0 + libjpeg-turbo 3.0.4
#                                 + zlib 1.3.1 first — SpanDSP 3.x requires
#                                 libtiff and libjpeg)
#   RNNoise (vendored zip)      -> rnnoise filter (xiph/rnnoise master
#                                 2024-03-22, sha256-pinned, see below)
#   opencore-amr 0.1.6          -> AMR-NB codec
#   bcg729 1.1.1                -> G.729 codec (Doubango pattern)
#   G.711 PCMU/PCMA needs no library (pure JNI code, no dep).
#
# Modes:
#   Android (default): ANDROID_NDK_ROOT=... RESIPSIP_DEPS_DIR=... [RESIPSIP_ABIS="armeabi-v7a arm64-v8a"]
#     -> $RESIPSIP_DEPS_DIR/<abi>/{include,lib} per ABI (API 24).
#   Host: HOST=1 RESIPSIP_DEPS_DIR=... -> $RESIPSIP_DEPS_DIR/host/{include,lib}
#     (used by the voice-test job: host smoke test + Opus loopback test.
#     OpenSSL for the host build comes from apt libssl-dev in the workflow,
#     so HOST skips OpenSSL but builds the audio/codec deps for the host
#     feature tests.)
#
# Feature gates (env, default on except where noted; OFF skips the dep):
#   RESIPSIP_ADDITIVE_VOICE=on|off (default on) -> webrtc-ap + speexdsp + spandsp
#   RESIPSIP_RNNOISE=on|off         (default on) -> librnnoise
#   RESIPSIP_G722=on|off            (default on) -> spandsp (shared with additive voice)
#   RESIPSIP_AMR_NB=on|off          (default on) -> opencore-amr
#   RESIPSIP_G729=on|off            (default on) -> bcg729
#   RESIPSIP_TLS=on|off             (default on) -> OpenSSL
#
# Every library is retried from a clean state; if one still fails the step
# FAILS (nothing is skipped or papered over). All versions are pinned tags.
set -uo pipefail
: "${RESIPSIP_DEPS_DIR:?set RESIPSIP_DEPS_DIR}"
MODDIR="$(cd "$(dirname "$0")" && pwd)"
OPENSSL_VER="3.5.0"
OPUS_VER="1.5.2"
SPANDSP_VER="3.1.1"
TIFF_VER="4.7.0"
JPEG_VER="3.0.4"
WEBRTC_VER="1.3"
WEBRTC_SHA256="95552fc17faa0202133707bbb3727e8c2cf64d4266fe31bfdb2298d769c1db75"
AMR_VER="0.1.6"
BCG729_VER="1.1.1"
SPEEXDSP_VER="1.2.1"
ZLIB_VER="1.3.1"
RNNOISE_SHA256="7bf08966da728e372152516fe5be55e88c119156b34eb67a053bbd398c878df6"
API=24
JOBS="$(nproc)"
SRC="${RESIPSIP_DEPS_SRC:-$RESIPSIP_DEPS_DIR/_src}"
mkdir -p "$RESIPSIP_DEPS_DIR" "$SRC"

fetch() {  # fetch <url> <dest-dir> [fallback-url] (tar.gz -> temp folder -> renamed only when COMPLETE)
	local url="$1" dest="$2" fallback="${3:-}" t="$2.part"
	[ -d "$dest" ] && return 0
	rm -rf "$t"; mkdir -p "$t"
	if ! curl -fsSL --retry 3 "$url" | tar xz -C "$t" --strip-components=1; then
		rm -rf "$t"
		[ -n "$fallback" ] || return 1
		mkdir -p "$t"
		curl -fsSL --retry 3 "$fallback" | tar xz -C "$t" --strip-components=1 || { rm -rf "$t"; return 1; }
	fi
	mv "$t" "$dest"
}

if [ "${HOST:-0}" = 1 ]; then
	ABIS="host"
else
	: "${ANDROID_NDK_ROOT:?set ANDROID_NDK_ROOT}"
	ABIS="${RESIPSIP_ABIS:-armeabi-v7a arm64-v8a}"
fi
echo "Building reSIProcate dependencies for: $ABIS"

# cmake wrapper: cmake_build <src> <abi> <log> [extra args...]
# Uses Ninja when available, otherwise the default (Unix Makefiles) generator.
cmake_build() {
	local s="$1" abi="$2" log="$3"; shift 3
	local P="$RESIPSIP_DEPS_DIR/$abi" B="$SRC/build-$abi-$$"
	local GEN=()
	command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)
	rm -rf "$B"
	if [ "$abi" = host ]; then
		( cmake -S "$s" -B "$B" "${GEN[@]}" -DCMAKE_BUILD_TYPE=Release \
			-DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
			-DCMAKE_INSTALL_PREFIX="$P" "$@" \
		  && cmake --build "$B" -j"$JOBS" && cmake --install "$B" ) >"$log" 2>&1
	else
		# NOTE: the NDK toolchain sets CMAKE_FIND_ROOT_PATH_MODE_PACKAGE
		# to ONLY, so find_package() ignores CMAKE_PREFIX_PATH entries
		# that are not under a find root (that is why belr could not
		# find BCToolbox on Android while the host build worked in the
		# belle-sip AAR). Adding the dep prefix to CMAKE_FIND_ROOT_PATH
		# fixes every find_package in the chain — OpenSSL here.
		( cmake -S "$s" -B "$B" "${GEN[@]}" \
			-DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
			-DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-$API \
			-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
			-DCMAKE_INSTALL_PREFIX="$P" -DCMAKE_FIND_ROOT_PATH="$P" "$@" \
		  && cmake --build "$B" -j"$JOBS" && cmake --install "$B" ) >"$log" 2>&1
	fi
	local rc=$?
	rm -rf "$B"
	return $rc
}

# autotools cross-build helper: autotools_build <src> <abi> <log> [configure args...]
# Sets CC/CXX/AR/RANLIB/STRIP to the NDK LLVM tools for the ABI.
# For host, uses the system compiler with the prefix on the path.
autotools_build() {
	local s="$1" abi="$2" log="$3"; shift 3
	local P="$RESIPSIP_DEPS_DIR/$abi"
	# MAKE_EXTRA (env, one string, e.g. 'CC_FOR_BUILD=gcc -I$P/include')
	# is passed to make as a SINGLE argument so a value with spaces
	# stays one variable assignment. Unquoted expansion would split it
	# and make would swallow '-I...' as its own option.
	local _extra=()
	[ -n "${MAKE_EXTRA:-}" ] && _extra=("$MAKE_EXTRA")
	if [ "$abi" = host ]; then
		( cd "$s" \
		  && make distclean >/dev/null 2>&1 || true \
		  && CFLAGS="-fPIC -O2 -Wno-error=implicit-function-declaration -Wno-error=implicit-int" \
		     CXXFLAGS="-fPIC -O2" \
		     CPPFLAGS="-I$P/include" LDFLAGS="-L$P/lib" \
		     ./configure --prefix="$P" --disable-shared --enable-static "$@" \
		  && make -j"$JOBS" "${_extra[@]}" \
		  && make install ) >"$log" 2>&1
		local rc=$?
		[ $rc -ne 0 ] && { echo "autotools build failed for host (see $log)"; tail -40 "$log"; }
		return $rc
	fi
	local TC="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin"
	local triple="" cctriple=""
	case "$abi" in
		arm64-v8a)   triple="aarch64-linux-android"; cctriple="aarch64-linux-android24" ;;
		armeabi-v7a) triple="arm-linux-androideabi"; cctriple="armv7a-linux-androideabi24" ;;
		*) echo "unknown ABI $abi for autotools build"; return 1 ;;
	esac
	export PATH="$TC:$PATH"
	# CPPFLAGS/LDFLAGS point at the same prefix so a later dep finds an
	# earlier one (spandsp's configure needs libtiff's tiffio.h + -ltiff).
	( cd "$s" \
	  && make distclean >/dev/null 2>&1 || true \
	  && CC="$TC/$cctriple-clang" CXX="$TC/$cctriple-clang++" \
	     AR="$TC/llvm-ar" RANLIB="$TC/llvm-ranlib" STRIP="$TC/llvm-strip" \
	     CFLAGS="-fPIC -O2 -Wno-error=implicit-function-declaration -Wno-error=implicit-int" \
	     CXXFLAGS="-fPIC -O2" \
	     CPPFLAGS="-I$P/include" LDFLAGS="-L$P/lib" \
	     ./configure --host="$triple" --prefix="$P" \
	       --disable-shared --enable-static "$@" \
	  && make -j"$JOBS" "${_extra[@]}" \
	  && make install ) >"$log" 2>&1
	local rc=$?
	[ $rc -ne 0 ] && { echo "autotools build failed for $abi (see $log)"; tail -40 "$log"; }
	return $rc
}

# ------------------------------------------------------------------ OpenSSL (Android only)
# Standard OpenSSL-for-Android recipe: ./Configure android-arm64 /
# android-arm with ANDROID_NDK_ROOT set; it finds the NDK clang itself.
# The workflow installs libssl-dev for the host build, so HOST skips this.
build_openssl() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi" target=""
	case "$abi" in
		arm64-v8a) target="android-arm64" ;;
		armeabi-v7a) target="android-arm" ;;
		*) echo "unknown ABI $abi for OpenSSL"; return 1 ;;
	esac
	fetch "https://www.openssl.org/source/openssl-${OPENSSL_VER}.tar.gz" "$SRC/openssl-${OPENSSL_VER}" || return 1
	# Rebuild from a clean tree each time (Configure caches the target).
	local log="$RESIPSIP_DEPS_DIR/openssl-$abi.log"
	# OpenSSL's Configure only uses clang when the NDK llvm bin dir is on
	# PATH and ANDROID_NDK_ROOT is set (it looks for ANDROID_NDK_ROOT, NOT
	# ANDROID_NDK_HOME; without clang on PATH it falls back to
	# arm-linux-androideabi-gcc, which NDK 26 no longer ships — same
	# failure the eXosip workflow hit first, see its build-aar.yml).
	local TC="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin"
	# Export (not a per-command prefix): Configure generates Makefiles
	# that call armv7a-linux-androideabi24-clang, and `make` runs in a
	# separate command — a `PATH=... cmd` prefix only covers that one
	# command, so `make` would fail with "clang: not found" (run
	# 44826621021). Exporting here covers Configure AND make.
	export PATH="$TC:$PATH"
	( cd "$SRC/openssl-${OPENSSL_VER}" \
	  && make distclean >/dev/null 2>&1 || true \
	  && ANDROID_NDK_ROOT="$ANDROID_NDK_ROOT" \
	     perl Configure "$target" "-D__ANDROID_API__=$API" \
	     --prefix="$P" --openssldir="$P/ssl" no-shared no-tests \
	  && make -j"$JOBS" build_libs \
	  && make install_sw ) >"$log" 2>&1
	local rc=$?
	[ $rc -eq 0 ] && [ -f "$P/lib/libssl.a" ] && [ -f "$P/lib/libcrypto.a" ] || { echo "OpenSSL build failed for $abi (see $log)"; echo "--- tail of $log ---"; tail -40 "$log"; return 1; }
	return 0
}

# ------------------------------------------------------------------ Opus 1.5.2
build_opus() {
	local abi="$1"
	fetch "https://github.com/xiph/opus/releases/download/v$OPUS_VER/opus-$OPUS_VER.tar.gz" "$SRC/opus-$OPUS_VER" || return 1
	cmake_build "$SRC/opus-$OPUS_VER" "$abi" "$RESIPSIP_DEPS_DIR/opus-$abi.log" \
		-DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF || return 1
	[ -f "$RESIPSIP_DEPS_DIR/$abi/lib/libopus.a" ] || { echo "libopus.a missing for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ zlib (needed by libtiff)
build_zlib() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://github.com/madler/zlib/archive/refs/tags/v$ZLIB_VER.tar.gz" \
		"$SRC/zlib-$ZLIB_VER" || return 1
	cmake_build "$SRC/zlib-$ZLIB_VER" "$abi" "$RESIPSIP_DEPS_DIR/zlib-$abi.log" || return 1
	[ -f "$P/lib/libz.a" ] || { echo "zlib build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ libjpeg-turbo (spandsp 3.x REQUIRES
# libjpeg). Static only; SIMD stays on (NEON on ARM).
build_libjpeg_turbo() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://github.com/libjpeg-turbo/libjpeg-turbo/archive/refs/tags/$JPEG_VER.tar.gz" \
		"$SRC/libjpeg-turbo-$JPEG_VER" || return 1
	cmake_build "$SRC/libjpeg-turbo-$JPEG_VER" "$abi" "$RESIPSIP_DEPS_DIR/libjpeg-turbo-$abi.log" \
		-DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_JAVA=OFF || return 1
	[ -f "$P/lib/libjpeg.a" ] || { echo "libjpeg-turbo build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ libtiff (spandsp 3.x REQUIRES it:
# "Cannot build without libtiff"). Only the library is built — no
# tools/tests/contrib/docs. jbig/lzma/zstd/webp support is forced OFF:
# those codecs auto-enable when the BUILD MACHINE has their -dev
# packages (the GitHub runner does), and then libtiff.a needs -lzstd /
# -llzma at link time, which spandsp's configure does not pass — so its
# TIFFOpen link test fails with "Cannot build without libtiff" even
# though libtiff built fine. zlib + jpeg support stay on (spandsp needs
# them; LIBS=-lz -ljpeg is passed to its configure).
build_libtiff() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://download.osgeo.org/libtiff/tiff-$TIFF_VER.tar.gz" \
		"$SRC/libtiff-$TIFF_VER" \
		"https://gitlab.com/libtiff/libtiff/-/archive/v$TIFF_VER/libtiff-v$TIFF_VER.tar.gz" || return 1
	cmake_build "$SRC/libtiff-$TIFF_VER" "$abi" "$RESIPSIP_DEPS_DIR/libtiff-$abi.log" \
		-Dtiff-tools=OFF -Dtiff-tests=OFF -Dtiff-contrib=OFF -Dtiff-docs=OFF \
		-Dzstd=OFF -Dlzma=OFF -Djbig=OFF -Dwebp=OFF \
		-DZLIB_INCLUDE_DIR="$P/include" -DZLIB_LIBRARY="$P/lib/libz.a" || return 1
	[ -f "$P/lib/libtiff.a" ] || { echo "libtiff build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ SpanDSP (plc + g722)
build_spandsp() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://github.com/freeswitch/spandsp/archive/refs/tags/v$SPANDSP_VER.tar.gz" \
		"$SRC/spandsp-$SPANDSP_VER" || return 1
	# The GitHub tarball needs autogen (no pre-generated configure).
	if [ ! -x "$SRC/spandsp-$SPANDSP_VER/configure" ]; then
		( cd "$SRC/spandsp-$SPANDSP_VER" && ./autogen.sh ) >"$RESIPSIP_DEPS_DIR/spandsp-autogen-$abi.log" 2>&1 || \
			{ echo "spandsp autogen failed"; tail -20 "$RESIPSIP_DEPS_DIR/spandsp-autogen-$abi.log"; return 1; }
	fi
	# libtiff.a needs -lz (ZIP codec); the configure tests link only
	# -ltiff/-ljpeg -lm, so pass the transitive libs explicitly.
	# The build also compiles HOST code-generator tools with
	# $(CC_FOR_BUILD); one of them includes spandsp.h -> tiffio.h.
	# For a cross-build, configure.ac respects a CC_FOR_BUILD configure
	# argument (Canadian-cross branch). For a NATIVE (host) build,
	# configure.ac OVERWRITES it with $(CC), so the configure argument
	# is a no-op there — the include path must instead ride on the make
	# command line (MAKE_EXTRA), which overrides the Makefile assignment.
	# No host libtiff-dev package is needed — the headers are
	# arch-independent and live in the prefix.
	MAKE_EXTRA="CC_FOR_BUILD=gcc -I$P/include" \
		autotools_build "$SRC/spandsp-$SPANDSP_VER" "$abi" "$RESIPSIP_DEPS_DIR/spandsp-$abi.log" \
		"LIBS=-lz -ljpeg" "CC_FOR_BUILD=gcc -I$P/include" || return 1
	[ -f "$P/lib/libspandsp.a" ] && [ -f "$P/include/spandsp.h" ] || \
		{ echo "SpanDSP build failed for $abi (libspandsp.a or spandsp.h missing)"; return 1; }
	return 0
}

# ------------------------------------------------------------------ SpeexDSP (additive voice NS / VAD / resampler)
build_speexdsp() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://github.com/xiph/speexdsp/archive/refs/tags/SpeexDSP-$SPEEXDSP_VER.tar.gz" \
		"$SRC/speexdsp-$SPEEXDSP_VER" \
		"https://ftp.osuosl.org/pub/xiph/releases/speex/speexdsp-$SPEEXDSP_VER.tar.gz" || return 1
	if [ ! -x "$SRC/speexdsp-$SPEEXDSP_VER/configure" ]; then
		( cd "$SRC/speexdsp-$SPEEXDSP_VER" && ./autogen.sh ) >"$RESIPSIP_DEPS_DIR/speexdsp-autogen-$abi.log" 2>&1 || \
			{ echo "speexdsp autogen failed"; tail -20 "$RESIPSIP_DEPS_DIR/speexdsp-autogen-$abi.log"; return 1; }
	fi
	autotools_build "$SRC/speexdsp-$SPEEXDSP_VER" "$abi" "$RESIPSIP_DEPS_DIR/speexdsp-$abi.log" || return 1
	[ -f "$P/lib/libspeexdsp.a" ] || { echo "SpeexDSP build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ webrtc-audio-processing 1.3 (additive voice AEC + AGC)
build_webrtc_aec() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	local S="$SRC/webrtc-audio-processing-$WEBRTC_VER"
	local TGZ="$SRC/webrtc-audio-processing-$WEBRTC_VER.tar.gz"
	# Download to a file first (not via fetch()) so the sha256 can be
	# verified before extracting.
	if [ ! -d "$S" ]; then
		[ -f "$TGZ" ] || curl -fsSL --retry 3 \
			"https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/webrtc-audio-processing-$WEBRTC_VER.tar.gz" \
			-o "$TGZ" || return 1
		echo "$WEBRTC_SHA256  $TGZ" | sha256sum -c - || { echo "webrtc tarball sha256 MISMATCH"; return 1; }
		rm -rf "$S.part"; mkdir -p "$S.part"
		tar xzf "$TGZ" --no-same-owner -C "$S.part" --strip-components=1 || { rm -rf "$S.part"; return 1; }
		mv "$S.part" "$S"
	fi
	local VENV="$SRC/webrtc-venv"
	if ! command -v meson >/dev/null 2>&1 || ! command -v ninja >/dev/null 2>&1; then
		if [ ! -x "$VENV/bin/meson" ]; then
			python3 -m venv "$VENV" || return 1
			"$VENV/bin/pip" install -q meson ninja || return 1
		fi
		export PATH="$VENV/bin:$PATH"
	fi
	command -v meson >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1 || \
		{ echo "meson/ninja still missing after venv install"; return 1; }
	local log="$RESIPSIP_DEPS_DIR/webrtc-$abi.log"
	local B="$SRC/build-webrtc-$abi-$$"
	local rc=0
	# GCC 15 (GitHub runner, 2026-11-27) dropped the transitive
	# <cstdint> include that Abseil 20230125 relied on, so its headers
	# fail with "'uintptr_t' does not name a type". Pre-include
	# <cstdint> (and <cstddef>) in every C++ translation unit via
	# CXXFLAGS — Meson bakes the env var into the build, and it is
	# additive (unlike -Dcpp_args, which would replace the project's
	# own flags). Harmless on older compilers.
	if [ "$abi" = host ]; then
		rm -rf "$B"
		# -Dlibdir=lib: native meson on Debian/Ubuntu defaults to the
		# multiarch libdir (lib/x86_64-linux-gnu), so the .a would land
		# outside $P/lib and the final check below would fail even
		# though the build succeeded (seen on CircleCI job #21).
		( CXXFLAGS="-include cstdint -include cstddef" meson setup "$B" "$S" --prefix="$P" \
			-Ddefault_library=static -Dbuildtype=release -Dgnustl=disabled \
			-Dlibdir=lib \
		  && ninja -C "$B" \
		  && meson install -C "$B" ) >"$log" 2>&1
		rc=$?
	else
		local XF="$SRC/webrtc-cross-$abi.txt"
		sed "s|@NDK@|$ANDROID_NDK_ROOT|g" "$MODDIR/webrtc-cross/android-$abi.txt" > "$XF" || return 1
		rm -rf "$B"
		( CXXFLAGS="-include cstdint -include cstddef" meson setup "$B" "$S" --cross-file "$XF" --prefix="$P" \
			-Ddefault_library=static -Dbuildtype=release -Dgnustl=disabled \
			-Dlibdir=lib \
		  && ninja -C "$B" \
		  && meson install -C "$B" ) >"$log" 2>&1
		rc=$?
	fi
	# Abseil static libs are NOT installed by meson install — copy
	# them from the build dir so the prefix is self-contained.
	# Meson builds them as THIN archives (members live in the build
	# dir as libabsl_X.a.p/*.o) — a thin .a copied elsewhere is
	# UNUSABLE: re-pack each one as a regular archive from its member
	# .o files while the build dir still exists (BareSip v2 lesson).
	if [ $rc -eq 0 ]; then
		cp "$B"/subprojects/abseil-cpp-*/libabsl_*.a "$P/lib/" 2>/dev/null || true
		local thin objs ar
		if [ "$abi" = host ]; then ar="ar"; else ar="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar"; fi
		for thin in "$P"/lib/libabsl_*.a; do
			[ -f "$thin" ] || continue
			objs=( "$B"/subprojects/abseil-cpp-*/"$(basename "$thin" .a)".a.p/*.o )
			[ -e "${objs[0]}" ] || { echo "absl objects missing for $thin"; return 1; }
			rm -f "$thin"
			"$ar" rcs "$thin" "${objs[@]}" || { echo "re-packing $thin failed"; return 1; }
			file "$thin" | grep -q "thin archive" && { echo "$thin is STILL a thin archive"; return 1; }
		done
	fi
	rm -rf "$B"
	[ $rc -eq 0 ] && [ -f "$P/lib/libwebrtc-audio-processing-1.a" ] || \
		{ echo "webrtc-audio-processing build failed for $abi (see $log)"; tail -30 "$log"; return 1; }
	return 0
}

# ------------------------------------------------------------------ RNNoise (rnnoise filter)
# xiph/rnnoise, BSD license. Plain C, no configure needed: the 6 core
# files compile directly (see src/compile.sh in the repo). Built for
# host AND Android. No release tags exist, so the zip is VENDORED in
# thirdparty/rnnoise/rnnoise-master.zip (master 2024-03-22, commit
# 6cbfd53eb348a8d394e0757b4025c6ded34eb2b6); the sha256 below pins it.
build_rnnoise() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	local S="$SRC/rnnoise-master"
	local TGZ="$MODDIR/thirdparty/rnnoise/rnnoise-master.zip"
	[ -f "$TGZ" ] || { echo "vendored rnnoise zip missing ($TGZ)"; return 1; }
	if [ ! -d "$S" ]; then
		echo "$RNNOISE_SHA256  $TGZ" | sha256sum -c - || { echo "rnnoise zip sha256 MISMATCH"; return 1; }
		rm -rf "$S.part"; mkdir -p "$S.part"
		unzip -q -o "$TGZ" -d "$S.part" || { rm -rf "$S.part"; return 1; }
		mv "$S.part/rnnoise-master" "$S"; rm -rf "$S.part"
	fi
	[ -f "$S/src/denoise.c" ] && [ -f "$S/include/rnnoise.h" ] || \
		{ echo "rnnoise source incomplete in $S"; return 1; }
	local log="$RESIPSIP_DEPS_DIR/rnnoise-$abi.log"
	local CC="gcc" AR="ar"
	if [ "$abi" != host ]; then
		local TC="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin"
		case "$abi" in
			arm64-v8a)   CC="$TC/aarch64-linux-android24-clang" ;;
			armeabi-v7a) CC="$TC/armv7a-linux-androideabi24-clang" ;;
			*) echo "unknown ABI $abi for RNNoise"; return 1 ;;
		esac
		AR="$TC/llvm-ar"
	fi
	mkdir -p "$P/lib" "$P/include"
	( cd "$S/src" \
	  && $CC -O2 -fPIC -I../include -I. -c denoise.c rnn.c rnn_data.c pitch.c kiss_fft.c celt_lpc.c \
	  && $AR rcs "$P/lib/librnnoise.a" denoise.o rnn.o rnn_data.o pitch.o kiss_fft.o celt_lpc.o \
	  && rm -f denoise.o rnn.o rnn_data.o pitch.o kiss_fft.o celt_lpc.o \
	  && cp ../include/rnnoise.h "$P/include/rnnoise.h" ) >"$log" 2>&1
	local rc=$?
	[ $rc -eq 0 ] && [ -f "$P/lib/librnnoise.a" ] || { echo "RNNoise build failed for $abi (see $log)"; tail -30 "$log"; return 1; }
	return 0
}

# ------------------------------------------------------------------ opencore-amr (AMR-NB enc/dec + AMR-WB dec)
build_opencore_amr() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://deb.debian.org/debian/pool/main/o/opencore-amr/opencore-amr_${AMR_VER}.orig.tar.gz" \
		"$SRC/opencore-amr-$AMR_VER" \
		"https://ftp.debian.org/debian/pool/main/o/opencore-amr/opencore-amr_${AMR_VER}.orig.tar.gz" || return 1
	autotools_build "$SRC/opencore-amr-$AMR_VER" "$abi" "$RESIPSIP_DEPS_DIR/opencore-amr-$abi.log" || return 1
	[ -f "$P/lib/libopencore-amrnb.a" ] && [ -f "$P/lib/libopencore-amrwb.a" ] || \
		{ echo "opencore-amr build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ bcg729 (G.729 codec, Doubango pattern)
build_bcg729() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	fetch "https://github.com/BelledonneCommunications/bcg729/archive/refs/tags/$BCG729_VER.tar.gz" \
		"$SRC/bcg729-$BCG729_VER" || return 1
	# -DCMAKE_C_STANDARD=11: GCC 15 defaults to C23, where the old
	# bcg729 1.1.1 code (implicit int / old-style declarations) is a
	# hard error; C11 keeps it compiling.
	# -DCMAKE_POLICY_VERSION_MINIMUM=3.5: bcg729's CMakeLists asks for
	# cmake_minimum_required 2.8, which CMake 4 (GitHub runner,
	# 2026-11-27) rejects outright — this flag lets it configure with
	# 3.5-era policies. The log tail is printed on failure (the
	# per-dep log is also uploaded by the workflow).
	cmake_build "$SRC/bcg729-$BCG729_VER" "$abi" "$RESIPSIP_DEPS_DIR/bcg729-$abi.log" \
		-DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DCMAKE_C_STANDARD=11 \
		-DCMAKE_POLICY_VERSION_MINIMUM=3.5 || \
		{ echo "bcg729 cmake build failed for $abi (see $RESIPSIP_DEPS_DIR/bcg729-$abi.log)"; tail -30 "$RESIPSIP_DEPS_DIR/bcg729-$abi.log"; return 1; }
	[ -f "$P/lib/libbcg729.a" ] || { echo "bcg729 build failed for $abi (libbcg729.a missing)"; return 1; }
	return 0
}

# ------------------------------------------------------------------ reSIProcate libraries for Android
# Cross-compiles the reSIProcate libraries the JNI links (rutil, resip,
# dum, resipmedia, reflow, reTurn, srtp2, resipares) for one Android ABI
# and copies the .a files into the deps prefix, where the JNI CMakeLists
# links them from. The third-party deps (OpenSSL etc.) must already be
# built into the same prefix (this runs after them in the main loop).
# This step was MISSING: build_deps.sh only built third-party deps, and
# no workflow step built reSIProcate for Android, so the Gradle build
# failed with "libresipmedia.a ... missing and no known rule to make it"
# (run 45970986490). The flags mirror the host build; TLS/DTLS follow
# RESIPSIP_TLS (DTLS needs TLS, and the workflow forces DTLS off when
# TLS is off). reflow/reTurn are always built (ICE is core; the JNI
# links them only when the workflow asks for ICE, unused code is not
# pulled into the .so from a static archive).
build_resiprocate() {
	local abi="$1" P="$RESIPSIP_DEPS_DIR/$abi"
	local SRC_ROOT="$(cd "$MODDIR/.." && pwd)"
	local B="$SRC/build-resip-$abi-$$"
	local log="$RESIPSIP_DEPS_DIR/resip-$abi.log"
	local WITH_SSL=ON USE_DTLS=ON
	if [ "${RESIPSIP_TLS:-on}" != on ]; then WITH_SSL=OFF; USE_DTLS=OFF; fi
	mkdir -p "$P/lib"
	# clock_gettime(CLOCK_MONOTONIC) is probed with check_c_source_runs
	# (try_run), which cannot run in cross-compiling mode -- preset it
	# (it works on Android) so configure does not error out.
	( cmake -S "$SRC_ROOT" -B "$B" -G Ninja \
		-DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
		-DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-$API \
		-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_CXX_STANDARD=17 \
		-DCMAKE_INSTALL_PREFIX="$P" -DCMAKE_FIND_ROOT_PATH="$P" \
		-DOPENSSL_ROOT_DIR="$P" \
		-DHAVE_CLOCK_GETTIME_MONOTONIC=1 -DHAVE_CLOCK_GETTIME_MONOTONIC_EXITCODE=0 \
		-DWITH_SSL=$WITH_SSL -DWITH_C_ARES=OFF -DUSE_POPT=OFF -DUSE_MAXMIND_GEOIP=OFF \
		-DUSE_DTLS=$USE_DTLS -DUSE_IPV6=ON -DUSE_CONTRIB=ON -DUSE_CONTRIB_NETXX=ON \
		-DBUILD_REPRO=OFF -DBUILD_RETURN=ON -DBUILD_REFLOW=ON -DBUILD_MEDIA=ON \
		-DBUILD_REND=OFF -DBUILD_TFM=OFF -DBUILD_P2P=OFF -DBUILD_RECON=OFF \
		-DBUILD_RECONSERVER=OFF -DBUILD_CLICKTOCALL=OFF -DBUILD_ICHAT_GW=OFF \
		-DBUILD_TELEPATHY_CM=OFF -DBUILD_TESTING=OFF -DBUILD_QPID_PROTON=OFF \
		-DRESIP_ASSERT_SYSLOG=OFF -DREGENERATE_MEDIA_SAMPLES=OFF -DBUILD_DSO_PLUGINS=OFF \
		-DUSE_MYSQL=OFF -DUSE_POSTGRESQL=OFF -DUSE_SOCI_POSTGRESQL=OFF -DUSE_SOCI_MYSQL=OFF \
		-DUSE_NETSNMP=OFF -DUSE_GSTREAMER=OFF -DUSE_KURENTO=OFF -DUSE_LIBWEBRTC=OFF \
		-DUSE_SIPXTAPI=OFF -DUSE_SIGCOMP=OFF -DUSE_FMT=OFF -DTEST_APPS=OFF \
	  && cmake --build "$B" -j"$JOBS" --target rutil resip dum resipmedia reflow reTurnCommon reTurnClient srtp2 resipares ) >"$log" 2>&1
	local rc=$?
	if [ $rc -ne 0 ]; then
		echo "reSIProcate Android build failed for $abi (see $log)"; tail -40 "$log"; rm -rf "$B"; return 1
	fi
	# Copy the generated headers the JNI needs (version.h is included
	# by resipsip_jni.cpp; config.h by reSIProcate headers). They are
	# generated in the build dir and would otherwise be deleted with it.
	for hdr in version.h config.h; do
		[ -f "$B/$hdr" ] && cp "$B/$hdr" "$P/include/" || echo "warning: $B/$hdr not generated"
	done
	# Copy the built archives into the deps prefix (build-dir layout
	# mirrors the source tree, same as the host build).
	local ok=1
	for spec in "rutil/librutil.a" "resip/stack/libresip.a" "resip/dum/libdum.a" "media/libresipmedia.a" "reflow/libreflow.a" "reTurn/client/libreTurnClient.a" "reTurn/libreTurnCommon.a" "contrib/srtp/libsrtp2.a" "rutil/dns/ares/libresipares.a"; do
		if [ -f "$B/$spec" ]; then cp "$B/$spec" "$P/lib/" || ok=0; else echo "reSIProcate Android lib missing: $B/$spec"; ok=0; fi
	done
	rm -rf "$B"
	[ $ok -eq 1 ] || { echo "reSIProcate Android libs incomplete for $abi (see $log)"; return 1; }
	return 0
}

for abi in $ABIS; do
	if [ "$abi" != host ]; then
		[ "${RESIPSIP_TLS:-on}" = on ] && { build_openssl "$abi" || { echo "FAIL OpenSSL $abi"; exit 1; }; echo "OK   OpenSSL $OPENSSL_VER $abi"; }
		# zlib is needed by libtiff (spandsp).
		if [ "${RESIPSIP_ADDITIVE_VOICE:-on}" = on ] || [ "${RESIPSIP_G722:-on}" = on ]; then
			build_zlib "$abi" || { echo "FAIL zlib $abi"; exit 1; }
			build_libjpeg_turbo "$abi" || { echo "FAIL libjpeg-turbo $abi"; exit 1; }
			build_libtiff "$abi" || { echo "FAIL libtiff $abi"; exit 1; }
			build_spandsp "$abi" || { echo "FAIL spandsp $abi"; exit 1; }
			echo "OK   SpanDSP $SPANDSP_VER $abi"
		fi
		if [ "${RESIPSIP_ADDITIVE_VOICE:-on}" = on ]; then
			build_speexdsp "$abi" || { echo "FAIL speexdsp $abi"; exit 1; }
			echo "OK   SpeexDSP $SPEEXDSP_VER $abi"
			build_webrtc_aec "$abi" || { echo "FAIL webrtc-audio-processing $abi"; exit 1; }
			echo "OK   webrtc-audio-processing $WEBRTC_VER $abi"
		fi
		[ "${RESIPSIP_AMR_NB:-on}" = on ] && { build_opencore_amr "$abi" || { echo "FAIL opencore-amr $abi"; exit 1; }; echo "OK   opencore-amr $AMR_VER $abi"; }
		[ "${RESIPSIP_G729:-on}" = on ] && { build_bcg729 "$abi" || { echo "FAIL bcg729 $abi"; exit 1; }; echo "OK   bcg729 $BCG729_VER $abi"; }
		# reSIProcate libraries for Android (the JNI links them from the deps prefix).
		build_resiprocate "$abi" || { echo "FAIL reSIProcate $abi"; exit 1; }
		echo "OK   reSIProcate libs $abi"
	else
		# HOST: same audio/codec deps (for the host feature tests), no OpenSSL.
		if [ "${RESIPSIP_ADDITIVE_VOICE:-on}" = on ] || [ "${RESIPSIP_G722:-on}" = on ]; then
			build_zlib "$abi" || { echo "FAIL zlib $abi"; exit 1; }
			build_libjpeg_turbo "$abi" || { echo "FAIL libjpeg-turbo $abi"; exit 1; }
			build_libtiff "$abi" || { echo "FAIL libtiff $abi"; exit 1; }
			build_spandsp "$abi" || { echo "FAIL spandsp $abi"; exit 1; }
			echo "OK   SpanDSP $SPANDSP_VER $abi"
		fi
		if [ "${RESIPSIP_ADDITIVE_VOICE:-on}" = on ]; then
			build_speexdsp "$abi" || { echo "FAIL speexdsp $abi"; exit 1; }
			echo "OK   SpeexDSP $SPEEXDSP_VER $abi"
			build_webrtc_aec "$abi" || { echo "FAIL webrtc-audio-processing $abi"; exit 1; }
			echo "OK   webrtc-audio-processing $WEBRTC_VER $abi"
		fi
		[ "${RESIPSIP_AMR_NB:-on}" = on ] && { build_opencore_amr "$abi" || { echo "FAIL opencore-amr $abi"; exit 1; }; echo "OK   opencore-amr $AMR_VER $abi"; }
		[ "${RESIPSIP_G729:-on}" = on ] && { build_bcg729 "$abi" || { echo "FAIL bcg729 $abi"; exit 1; }; echo "OK   bcg729 $BCG729_VER $abi"; }
	fi
	build_opus "$abi" || { echo "FAIL Opus $abi"; exit 1; }
	echo "OK   Opus $OPUS_VER $abi"
	# RNNoise: host AND Android, default on.
	[ "${RESIPSIP_RNNOISE:-on}" = on ] && { build_rnnoise "$abi" || { echo "FAIL rnnoise $abi"; exit 1; }; echo "OK   RNNoise $abi"; }
done
echo "All reSIProcate dependencies built."
