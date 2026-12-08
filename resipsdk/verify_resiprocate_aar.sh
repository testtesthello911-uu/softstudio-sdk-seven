#!/usr/bin/env bash
# verify_resiprocate_aar.sh — standalone verifier for the reSIProcate AAR.
# Usage:
#   RESIP_AAR=<path to resipsip-release.aar> \
#   RESIP_ABIS="arm64-v8a,armeabi-v7a" \
#   RESIP_AUDIO=on RESIP_ICE=on RESIP_DTLS=on RESIP_TLS=on \
#   RESIP_ADDITIVE_VOICE=on RESIP_RNNOISE=on RESIP_HANGUP_WATCH=on \
#   RESIP_CHAT=on RESIP_G711=on RESIP_G722=on RESIP_AMR_NB=on \
#   RESIP_G729=on RESIP_RTP_ENGINE=on RESIP_VAD=on RESIP_RTCP_FB=on \
#   RESIP_PRESENCE=on RESIP_TRANSCODE=on RESIP_RTP_TIMEOUT=on RESIP_DTMF=on \
#   ./verify_resiprocate_aar.sh
# Every feature that is ON must have its marker symbol in the AAR;
# every feature that is OFF must NOT have it (negative check). A missing
# required marker or a present forbidden marker fails loudly.
# Exit 0 = VERIFY: PASS, non-zero = VERIFY: FAIL.
#
# Markers (per-feature C functions in resipsip_audio.cpp /
# resipsip_watch.cpp are #ifdef-guarded, so they are the reliable
# per-feature markers; library symbols are only used where the library
# is linked for that feature alone):
#   Core (always)  JNI nativeVersion/stackNew/uriParse/buildInvite/
#                  buildSdp
#   Opus (audio)   opus_encoder_create + JNI opusEncode/opusDecode
#   ICE (ice)      JNI flowManagerNew/flowManagerDestroy
#   TLS (tls)      SSL_new (OpenSSL linked only when tls=on)
#   DTLS (dtls)    NO .so marker — DTLS is a reflow build flag
#                  (USE_DTLS); the workflow greps the build log for
#                  -DUSE_DTLS=ON instead. See NOTE below.
#   Additive voice JNI audioChainNew/audioChainProcess/resampleNew +
#                  resip_audio_chain_new + AudioProcessingBuilder
#                  (mangled C++ symbol in libwebrtc-audio-processing-1.a)
#                  + speex_preprocess_state_init (SpeexDSP)
#                  + resip_audio_plc_fillin (SpanDSP PLC wrapper)
#   RNNoise        JNI rnnoiseNew + resip_rnnoise_new + rnnoise_create
#   Hangup watcher JNI hangupWatchNew + resip_watch_new
#   Chat           JNI pagerMessageSend/dumNew + resip_dum_pager_send
#   G.711          JNI g711EncodeUlaw + resip_g711_ulaw_encode
#   G.722          JNI g722Encode + resip_g722_encode
#                  (g722_encode_init is NOT a forbid marker: SpanDSP is
#                  also linked for PLC when additive voice is on)
#   AMR-NB         JNI amrNbEncode + resip_amr_encode +
#                  Encoder_Interface_Encode (opencore-amr)
#   G.729          JNI g729Encode + resip_g729_encode +
#                  initBcg729EncoderChannel (bcg729)
#   RTP engine     JNI rtpEngineNew + resip_rtp_engine_new +
#                  jb_put (vendored jitter buffer) +
#                  opus_encoder_create (already required by audio=on;
#                  the engine needs Opus). The engine requires audio +
#                  ice + additive_voice on — when rtp_engine is on but
#                  any of those is off, the AAR build itself fails in
#                  CMake, so there is no silent half-engine AAR.
#   VAD (round 2)  JNI vadNew + resip_vad_new (resipsip_audio.cpp,
#                  #ifdef RESIPSIP_WITH_VAD)
#   RTCP FB (round 2) resip_rtcp_build_nack + resip_opus_adapt
#                  (resipsip_rtcp.c, only compiled when rtcp_fb=on;
#                  no separate JNI — the feedback lives inside the RTP
#                  engine, gated by RESIPSIP_WITH_RTCP_FB)
#   Presence (round 2) JNI presenceSubscribe + resip_presence_subscribe
#                  (resipsip_watch.cpp, #ifdef RESIPSIP_WITH_PRESENCE)
#   Transcode (round 2) JNI transcodeNewG711U + resip_transcode_new
#   DTMF (Wave 2)  JNI rtpEngineSendDtmf + resip_dtmf_build_payload
#                  (resipsip_dtmf.c, only compiled when dtmf=on)
#   MOS (Wave 2)   resip_mos_estimate — ALWAYS ON (pure code, no
#                  option), so it is a need-only marker (no forbid).
#                  (resipsip_transcode.cpp, only compiled when
#                  transcode=on)
#   RTP timeout (round 2) JNI hangupWatchSetRtpTimeout +
#                  resip_watch_set_rtp_timeout (resipsip_watch.cpp,
#                  #ifdef RESIPSIP_WITH_RTP_TIMEOUT)
# No AppLock code anywhere in the AAR (user dropped app lock).
# The session-timer default (20 s) and the watcher silence-probe
# defaults are C statics / runtime values — not visible in the .so.
# The host watch_test.c verifies them (MESSAGE loopback + silence
# probe firing + RTP-alive suppressing it), and ResipSip exposes them
# at runtime. The DUM BYE/CANCEL trace path needs a real INVITE
# dialog and is NOT host-proven — it must be proven on a real call.
set -uo pipefail
: "${RESIP_AAR:?set RESIP_AAR}"
ABIS="${RESIP_ABIS:-arm64-v8a}"
FAILURES=0

need() { # need <feature-env-value> <marker> <feature-name> <where>
	if [ "$1" = on ]; then
		if grep -q "$2" "$4"; then
			echo "PASS $3: marker $2 present"
		else
			echo "FAIL $3: marker $2 MISSING (feature is on)"
			FAILURES=$((FAILURES + 1))
		fi
	fi
}
forbid() { # forbid <feature-env-value> <marker> <feature-name> <where>
	if [ "$1" != on ]; then
		if grep -q "$2" "$4"; then
			echo "FAIL $3: marker $2 PRESENT but feature is off"
			FAILURES=$((FAILURES + 1))
		else
			echo "PASS $3: marker $2 absent (feature off)"
		fi
	fi
}

AAR="$RESIP_AAR"
[ -f "$AAR" ] || { echo "FAIL: AAR not found: $AAR"; exit 1; }
echo "Verifying $AAR (ABIs: $ABIS)"
echo "Selection: audio=${RESIP_AUDIO:-on} ice=${RESIP_ICE:-on} dtls=${RESIP_DTLS:-on} tls=${RESIP_TLS:-on} additive_voice=${RESIP_ADDITIVE_VOICE:-on} rnnoise=${RESIP_RNNOISE:-on} hangup_watch=${RESIP_HANGUP_WATCH:-on} chat=${RESIP_CHAT:-on} g711=${RESIP_G711:-on} g722=${RESIP_G722:-on} amr_nb=${RESIP_AMR_NB:-on} g729=${RESIP_G729:-on} rtp_engine=${RESIP_RTP_ENGINE:-on} vad=${RESIP_VAD:-on} rtcp_fb=${RESIP_RTCP_FB:-on} presence=${RESIP_PRESENCE:-on} transcode=${RESIP_TRANSCODE:-on} rtp_timeout=${RESIP_RTP_TIMEOUT:-on} dtmf=${RESIP_DTMF:-on}"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
unzip -Z1 "$AAR" > "$WORK/aar-contents.txt"
unzip -q -o "$AAR" 'jni/*' -d "$WORK/so"
unzip -q -o "$AAR" classes.jar -d "$WORK/jar"
unzip -Z1 "$WORK/jar/classes.jar" > "$WORK/classes-contents.txt"

# --- AAR layout (per ABI) ---
for ABI in $(echo "$ABIS" | tr ',' ' '); do
	for so in libresipsip_jni.so libc++_shared.so; do
		if grep -q "^jni/$ABI/$so" "$WORK/aar-contents.txt"; then
			echo "PASS $ABI: $so in AAR"
		else
			echo "FAIL $ABI: $so MISSING from AAR"; FAILURES=$((FAILURES + 1))
		fi
	done
done

# --- Java classes (always) ---
for cls in com/softstudio/resipsip/ResipSip.class com/softstudio/resipsip/BuildConfig.class com/softstudio/resipsip/Features.class com/softstudio/resipsip/PresenceManager.class com/softstudio/resipsip/ResipCallService.class com/softstudio/resipsip/ResipAudioRouter.class; do
	if grep -q "$cls" "$WORK/classes-contents.txt"; then
		echo "PASS class: $cls"
	else
		echo "FAIL class missing: $cls"; FAILURES=$((FAILURES + 1))
	fi
done

# --- native symbols, per ABI ---
# NOTE: nm output goes to a FILE, never through a pipe — a pipe + grep -q
# under pipefail races (grep exits early on match -> writer gets Broken
# pipe -> the check fails although the symbol exists). That exact race
# produced false negatives in the Linphone verify step (run 8, attempt 2).
for so in $(find "$WORK/so" -name 'libresipsip_jni.so'); do
	ABI="$(basename "$(dirname "$so")")"
	echo "--- $ABI: $so ---"
	nm -D "$so" > "$WORK/symbols-$ABI.txt" 2>/dev/null || { echo "FAIL: nm -D failed on $so"; FAILURES=$((FAILURES + 1)); continue; }
	SYM="$WORK/symbols-$ABI.txt"
	# Always-on core JNI
	need on "Java_com_softstudio_resipsip_ResipSip_nativeVersion" "ResipSip.nativeVersion JNI" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_stackNew" "ResipSip.stackNew JNI" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_stackAddTransport" "ResipSip.stackAddTransport JNI (F1 transport)" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_stackSetTlsCaPem" "ResipSip.stackSetTlsCaPem JNI (F2 TLS trust)" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_uriParse" "ResipSip.uriParse JNI" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_buildInvite" "ResipSip.buildInvite JNI" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_buildSdp" "ResipSip.buildSdp JNI" "$SYM"
	need on "Java_com_softstudio_resipsip_ResipSip_buildSdpPort" "ResipSip.buildSdpPort JNI (F1 offer)" "$SYM"
	# Opus (audio)
	need "${RESIP_AUDIO:-on}" "opus_encoder_create" "Opus" "$SYM"
	forbid "${RESIP_AUDIO:-on}" "opus_encoder_create" "Opus" "$SYM"
	need "${RESIP_AUDIO:-on}" "Java_com_softstudio_resipsip_ResipSip_opusEncode" "ResipSip.opusEncode JNI" "$SYM"
	forbid "${RESIP_AUDIO:-on}" "Java_com_softstudio_resipsip_ResipSip_opusEncode" "ResipSip.opusEncode JNI" "$SYM"
	# ICE (reflow)
	need "${RESIP_ICE:-on}" "Java_com_softstudio_resipsip_ResipSip_flowManagerNew" "ResipSip.flowManagerNew JNI" "$SYM"
	forbid "${RESIP_ICE:-on}" "Java_com_softstudio_resipsip_ResipSip_flowManagerNew" "ResipSip.flowManagerNew JNI" "$SYM"
	# TLS (OpenSSL)
	need "${RESIP_TLS:-on}" "SSL_new" "TLS (OpenSSL)" "$SYM"
	forbid "${RESIP_TLS:-on}" "SSL_new" "TLS (OpenSSL)" "$SYM"
	# Additive voice
	need "${RESIP_ADDITIVE_VOICE:-on}" "Java_com_softstudio_resipsip_ResipSip_audioChainNew" "ResipSip.audioChainNew JNI" "$SYM"
	forbid "${RESIP_ADDITIVE_VOICE:-on}" "Java_com_softstudio_resipsip_ResipSip_audioChainNew" "ResipSip.audioChainNew JNI" "$SYM"
	need "${RESIP_ADDITIVE_VOICE:-on}" "resip_audio_chain_new" "audio chain (resipsip_audio)" "$SYM"
	forbid "${RESIP_ADDITIVE_VOICE:-on}" "resip_audio_chain_new" "audio chain (resipsip_audio)" "$SYM"
	need "${RESIP_ADDITIVE_VOICE:-on}" "AudioProcessingBuilder" "WebRTC APM (AudioProcessingBuilder)" "$SYM"
	forbid "${RESIP_ADDITIVE_VOICE:-on}" "AudioProcessingBuilder" "WebRTC APM (AudioProcessingBuilder)" "$SYM"
	need "${RESIP_ADDITIVE_VOICE:-on}" "speex_preprocess_state_init" "SpeexDSP NS/VAD" "$SYM"
	forbid "${RESIP_ADDITIVE_VOICE:-on}" "speex_preprocess_state_init" "SpeexDSP NS/VAD" "$SYM"
	need "${RESIP_ADDITIVE_VOICE:-on}" "resip_audio_plc_fillin" "PLC wrapper" "$SYM"
	forbid "${RESIP_ADDITIVE_VOICE:-on}" "resip_audio_plc_fillin" "PLC wrapper" "$SYM"
	# RNNoise
	need "${RESIP_RNNOISE:-on}" "Java_com_softstudio_resipsip_ResipSip_rnnoiseNew" "ResipSip.rnnoiseNew JNI" "$SYM"
	forbid "${RESIP_RNNOISE:-on}" "Java_com_softstudio_resipsip_ResipSip_rnnoiseNew" "ResipSip.rnnoiseNew JNI" "$SYM"
	need "${RESIP_RNNOISE:-on}" "rnnoise_create" "RNNoise (librnnoise)" "$SYM"
	forbid "${RESIP_RNNOISE:-on}" "rnnoise_create" "RNNoise (librnnoise)" "$SYM"
	# Hangup watcher
	need "${RESIP_HANGUP_WATCH:-on}" "Java_com_softstudio_resipsip_ResipSip_hangupWatchNew" "ResipSip.hangupWatchNew JNI" "$SYM"
	forbid "${RESIP_HANGUP_WATCH:-on}" "Java_com_softstudio_resipsip_ResipSip_hangupWatchNew" "ResipSip.hangupWatchNew JNI" "$SYM"
	need "${RESIP_HANGUP_WATCH:-on}" "resip_watch_new" "hangup watcher (resipsip_watch)" "$SYM"
	forbid "${RESIP_HANGUP_WATCH:-on}" "resip_watch_new" "hangup watcher (resipsip_watch)" "$SYM"
	# Chat (DUM). dumNew exists when chat OR watcher is on.
	if [ "${RESIP_CHAT:-on}" = on ] || [ "${RESIP_HANGUP_WATCH:-on}" = on ]; then
		need on "Java_com_softstudio_resipsip_ResipSip_dumNew" "ResipSip.dumNew JNI (chat or watcher)" "$SYM"
		# Call layer (fake-hunt Phase 2, F1): same gating as dumNew.
		need on "Java_com_softstudio_resipsip_ResipSip_dumRegister" "ResipSip.dumRegister JNI" "$SYM"
		need on "Java_com_softstudio_resipsip_ResipSip_dumCall" "ResipSip.dumCall JNI" "$SYM"
		need on "Java_com_softstudio_resipsip_ResipSip_dumAnswerCall" "ResipSip.dumAnswerCall JNI" "$SYM"
		need on "Java_com_softstudio_resipsip_ResipSip_dumHangupCall" "ResipSip.dumHangupCall JNI" "$SYM"
		need on "Java_com_softstudio_resipsip_ResipSip_dumRejectCall" "ResipSip.dumRejectCall JNI" "$SYM"
		need on "Java_com_softstudio_resipsip_ResipSip_dumSetSessionTime" "ResipSip.dumSetSessionTime JNI (H3)" "$SYM"
	else
		if grep -q "Java_com_softstudio_resipsip_ResipSip_dumNew" "$SYM"; then
			echo "FAIL ResipSip.dumNew JNI: marker PRESENT but chat and watcher are both off"; FAILURES=$((FAILURES + 1))
		else
			echo "PASS ResipSip.dumNew JNI: marker absent (chat and watcher off)"
		fi
		for m in dumRegister dumCall dumAnswerCall dumHangupCall dumRejectCall dumSetSessionTime; do
			if grep -q "Java_com_softstudio_resipsip_ResipSip_$m" "$SYM"; then
				echo "FAIL ResipSip.$m JNI: marker PRESENT but chat and watcher are both off"; FAILURES=$((FAILURES + 1))
			else
				echo "PASS ResipSip.$m JNI: marker absent (chat and watcher off)"
			fi
		done
	fi
	need "${RESIP_CHAT:-on}" "Java_com_softstudio_resipsip_ResipSip_pagerMessageSend" "ResipSip.pagerMessageSend JNI" "$SYM"
	forbid "${RESIP_CHAT:-on}" "Java_com_softstudio_resipsip_ResipSip_pagerMessageSend" "ResipSip.pagerMessageSend JNI" "$SYM"
	need "${RESIP_CHAT:-on}" "resip_dum_pager_send" "DUM pager send" "$SYM"
	forbid "${RESIP_CHAT:-on}" "resip_dum_pager_send" "DUM pager send" "$SYM"
	# G.711
	need "${RESIP_G711:-on}" "Java_com_softstudio_resipsip_ResipSip_g711EncodeUlaw" "ResipSip.g711EncodeUlaw JNI" "$SYM"
	forbid "${RESIP_G711:-on}" "Java_com_softstudio_resipsip_ResipSip_g711EncodeUlaw" "ResipSip.g711EncodeUlaw JNI" "$SYM"
	need "${RESIP_G711:-on}" "resip_g711_ulaw_encode" "G.711 wrapper" "$SYM"
	forbid "${RESIP_G711:-on}" "resip_g711_ulaw_encode" "G.711 wrapper" "$SYM"
	# G.722
	need "${RESIP_G722:-on}" "Java_com_softstudio_resipsip_ResipSip_g722Encode" "ResipSip.g722Encode JNI" "$SYM"
	forbid "${RESIP_G722:-on}" "Java_com_softstudio_resipsip_ResipSip_g722Encode" "ResipSip.g722Encode JNI" "$SYM"
	need "${RESIP_G722:-on}" "resip_g722_encode" "G.722 wrapper" "$SYM"
	forbid "${RESIP_G722:-on}" "resip_g722_encode" "G.722 wrapper" "$SYM"
	# AMR-NB
	need "${RESIP_AMR_NB:-on}" "Java_com_softstudio_resipsip_ResipSip_amrNbEncode" "ResipSip.amrNbEncode JNI" "$SYM"
	forbid "${RESIP_AMR_NB:-on}" "Java_com_softstudio_resipsip_ResipSip_amrNbEncode" "ResipSip.amrNbEncode JNI" "$SYM"
	need "${RESIP_AMR_NB:-on}" "Encoder_Interface_Encode" "AMR-NB (opencore-amr)" "$SYM"
	forbid "${RESIP_AMR_NB:-on}" "Encoder_Interface_Encode" "AMR-NB (opencore-amr)" "$SYM"
	# G.729
	need "${RESIP_G729:-on}" "Java_com_softstudio_resipsip_ResipSip_g729Encode" "ResipSip.g729Encode JNI" "$SYM"
	forbid "${RESIP_G729:-on}" "Java_com_softstudio_resipsip_ResipSip_g729Encode" "ResipSip.g729Encode JNI" "$SYM"
	need "${RESIP_G729:-on}" "initBcg729EncoderChannel" "G.729 (bcg729)" "$SYM"
	forbid "${RESIP_G729:-on}" "initBcg729EncoderChannel" "G.729 (bcg729)" "$SYM"
	# RTP media engine (requires audio + ice + additive_voice on)
	need "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineNew" "ResipSip.rtpEngineNew JNI" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineNew" "ResipSip.rtpEngineNew JNI" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "resip_rtp_engine_new" "RTP engine (resipsip_rtp)" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "resip_rtp_engine_new" "RTP engine (resipsip_rtp)" "$SYM"
	# TURN (fake-hunt Phase 2, F3): allocation at engine creation +
	# relay address for the SDP c= line.
	need "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineNewTurn" "ResipSip.rtpEngineNewTurn JNI (F3 TURN)" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineNewTurn" "ResipSip.rtpEngineNewTurn JNI (F3 TURN)" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineLocalAddress" "ResipSip.rtpEngineLocalAddress JNI (F3 relay addr)" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineLocalAddress" "ResipSip.rtpEngineLocalAddress JNI (F3 relay addr)" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "resip_rtp_engine_new_turn" "TURN engine (resipsip_rtp)" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "resip_rtp_engine_new_turn" "TURN engine (resipsip_rtp)" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "resip_rtp_engine_local_address" "local address (resipsip_rtp)" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "resip_rtp_engine_local_address" "local address (resipsip_rtp)" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "jb_put" "jitter buffer (jbuf)" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "jb_put" "jitter buffer (jbuf)" "$SYM"
	# Standalone VAD (round 2)
	need "${RESIP_VAD:-on}" "Java_com_softstudio_resipsip_ResipSip_vadNew" "ResipSip.vadNew JNI" "$SYM"
	forbid "${RESIP_VAD:-on}" "Java_com_softstudio_resipsip_ResipSip_vadNew" "ResipSip.vadNew JNI" "$SYM"
	need "${RESIP_VAD:-on}" "resip_vad_new" "standalone VAD (resipsip_audio)" "$SYM"
	forbid "${RESIP_VAD:-on}" "resip_vad_new" "standalone VAD (resipsip_audio)" "$SYM"
	# RTCP feedback (round 2): NACK + adaptive Opus. No separate JNI —
	# the feedback lives inside the RTP engine.
	need "${RESIP_RTCP_FB:-on}" "resip_rtcp_build_nack" "RTCP NACK (resipsip_rtcp)" "$SYM"
	forbid "${RESIP_RTCP_FB:-on}" "resip_rtcp_build_nack" "RTCP NACK (resipsip_rtcp)" "$SYM"
	need "${RESIP_RTCP_FB:-on}" "resip_opus_adapt" "adaptive Opus (resipsip_rtcp)" "$SYM"
	forbid "${RESIP_RTCP_FB:-on}" "resip_opus_adapt" "adaptive Opus (resipsip_rtcp)" "$SYM"
	need "${RESIP_RTCP_FB:-on}" "resip_rtx_store" "RTX cache (resipsip_rtcp)" "$SYM"
	forbid "${RESIP_RTCP_FB:-on}" "resip_rtx_store" "RTX cache (resipsip_rtcp)" "$SYM"
	need "${RESIP_RTCP_FB:-on}" "resip_rtcp_build_sr" "RTCP Sender Report (resipsip_rtcp)" "$SYM"
	forbid "${RESIP_RTCP_FB:-on}" "resip_rtcp_build_sr" "RTCP Sender Report (resipsip_rtcp)" "$SYM"
	# DTMF (Wave 2): RFC 2833 telephone-events.
	need "${RESIP_DTMF:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineSendDtmf" "ResipSip.rtpEngineSendDtmf JNI" "$SYM"
	forbid "${RESIP_DTMF:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineSendDtmf" "ResipSip.rtpEngineSendDtmf JNI" "$SYM"
	need "${RESIP_DTMF:-on}" "resip_dtmf_build_payload" "DTMF payload (resipsip_dtmf)" "$SYM"
	forbid "${RESIP_DTMF:-on}" "resip_dtmf_build_payload" "DTMF payload (resipsip_dtmf)" "$SYM"
	need "${RESIP_DTMF:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEnginePollDtmf" "ResipSip.rtpEnginePollDtmf JNI" "$SYM"
	forbid "${RESIP_DTMF:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEnginePollDtmf" "ResipSip.rtpEnginePollDtmf JNI" "$SYM"
	# MOS (Wave 2): E-model, always on — need-only (no forbid: the
	# symbol is present in every build, ON or OFF).
	need "on" "resip_mos_estimate" "E-model MOS (resipsip_mos)" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineSetProfile" "ResipSip.rtpEngineSetProfile JNI" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineSetProfile" "ResipSip.rtpEngineSetProfile JNI" "$SYM"
	need "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineMos" "ResipSip.rtpEngineMos JNI" "$SYM"
	forbid "${RESIP_RTP_ENGINE:-on}" "Java_com_softstudio_resipsip_ResipSip_rtpEngineMos" "ResipSip.rtpEngineMos JNI" "$SYM"
	# Presence / BLF / MWI (round 2)
	need "${RESIP_PRESENCE:-on}" "Java_com_softstudio_resipsip_ResipSip_presenceSubscribe" "ResipSip.presenceSubscribe JNI" "$SYM"
	forbid "${RESIP_PRESENCE:-on}" "Java_com_softstudio_resipsip_ResipSip_presenceSubscribe" "ResipSip.presenceSubscribe JNI" "$SYM"
	need "${RESIP_PRESENCE:-on}" "resip_presence_subscribe" "presence (resipsip_watch)" "$SYM"
	forbid "${RESIP_PRESENCE:-on}" "resip_presence_subscribe" "presence (resipsip_watch)" "$SYM"
	need "${RESIP_PRESENCE:-on}" "Java_com_softstudio_resipsip_ResipSip_dumSetCredential" "ResipSip.dumSetCredential JNI" "$SYM"
	forbid "${RESIP_PRESENCE:-on}" "Java_com_softstudio_resipsip_ResipSip_dumSetCredential" "ResipSip.dumSetCredential JNI" "$SYM"
	# G.711 <-> Opus transcoding (round 2)
	need "${RESIP_TRANSCODE:-on}" "Java_com_softstudio_resipsip_ResipSip_transcodeNewG711U" "ResipSip.transcodeNewG711U JNI" "$SYM"
	forbid "${RESIP_TRANSCODE:-on}" "Java_com_softstudio_resipsip_ResipSip_transcodeNewG711U" "ResipSip.transcodeNewG711U JNI" "$SYM"
	need "${RESIP_TRANSCODE:-on}" "resip_transcode_new" "transcoder (resipsip_transcode)" "$SYM"
	forbid "${RESIP_TRANSCODE:-on}" "resip_transcode_new" "transcoder (resipsip_transcode)" "$SYM"
	# RTP-timeout gating (round 2)
	need "${RESIP_RTP_TIMEOUT:-on}" "Java_com_softstudio_resipsip_ResipSip_hangupWatchSetRtpTimeout" "ResipSip.hangupWatchSetRtpTimeout JNI" "$SYM"
	forbid "${RESIP_RTP_TIMEOUT:-on}" "Java_com_softstudio_resipsip_ResipSip_hangupWatchSetRtpTimeout" "ResipSip.hangupWatchSetRtpTimeout JNI" "$SYM"
	need "${RESIP_RTP_TIMEOUT:-on}" "resip_watch_set_rtp_timeout" "RTP-timeout gate (resipsip_watch)" "$SYM"
	forbid "${RESIP_RTP_TIMEOUT:-on}" "resip_watch_set_rtp_timeout" "RTP-timeout gate (resipsip_watch)" "$SYM"
	# No AppLock code anywhere (user dropped app lock 2026-11-23).
	if grep -q "AppLock\|allowed_package\|allowed_sha256" "$SYM"; then
		echo "FAIL AppLock: app-lock markers present in $ABI .so (app lock was dropped)"; FAILURES=$((FAILURES + 1))
	else
		echo "PASS AppLock: no app-lock markers in $ABI .so"
	fi
done

# --- honest negative checks (nothing that must not be there) ---
if grep -q "libvpx\.so\|libspandsp\.so\|libwebrtc" "$WORK/aar-contents.txt"; then echo "FAIL: dep libs leaked into the AAR as separate .so files"; FAILURES=$((FAILURES + 1)); else echo "PASS: no separate dep .so files in the AAR"; fi
if grep -q "AppLock" "$WORK/classes-contents.txt"; then echo "FAIL: AppLock class in the AAR"; FAILURES=$((FAILURES + 1)); else echo "PASS: no AppLock class in the AAR"; fi
# Zero Firebase / FCM: no Firebase or FCM classes or google-services anywhere.
if grep -qi "firebase\|com/google/android/gms\|google-services" "$WORK/classes-contents.txt"; then echo "FAIL: Firebase/FCM markers in the AAR classes"; FAILURES=$((FAILURES + 1)); else echo "PASS: no Firebase/FCM in the AAR classes"; fi
if unzip -Z1 "$AAR" | grep -qi "firebase\|google-services"; then echo "FAIL: Firebase/FCM files in the AAR"; FAILURES=$((FAILURES + 1)); else echo "PASS: no Firebase/FCM files in the AAR"; fi

# --- config defaults note (not verifiable from the .so) ---
echo "NOTE: DTLS is a reflow build flag (USE_DTLS) with no .so marker — the workflow greps the host build log for -DUSE_DTLS=ON. The session-timer default (20 s) and watcher silence-probe defaults are runtime values, proven by the host watch_test.c (MESSAGE loopback + silence probe firing + RTP-alive suppressing it) and sip_call_test.c (REGISTER + INVITE/answer + peer BYE/CANCEL trace + session-timer refresh + refresh no-answer termination)."

if [ "$FAILURES" = 0 ]; then
	echo "VERIFY: PASS"
	exit 0
else
	echo "VERIFY: FAIL ($FAILURES failures)"
	exit 1
fi
