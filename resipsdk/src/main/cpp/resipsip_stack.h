// SIP transport C API for the reSIProcate AAR (fake-hunt Phase 2, F1/F2).
//
// The AAR's SipStack previously had NO transport API: stackNew() created
// a bare SipStack with no socket, so no SIP message could ever be sent or
// received through the public API. These functions are the thin C layer
// the JNI (resipsip_jni.cpp: stackAddTransport / stackSetTlsCaPem) and the
// host tests call. No JNI, no Android — pure resip.
//
//   transport: 0 = UDP, 1 = TCP, 2 = TLS (SIP over TLS, RFC 3261 §19.1).
//   Returns 0 on success, -1 on error, -2 when TLS was requested but this
//   build has no TLS support (built with tls=off / no USE_SSL).
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Add a SIP transport to a stack (SipStack handle from stackNew()).
// Call once per transport, after stackNew(), before dumNew()/dumProcess().
//   port: local port (0 = the OS picks one).
//   ip: local interface IP to bind ("" or NULL = all interfaces).
//   domain: SIP domain name for a TLS transport (certificate identity).
//     "" = NO client certificate: the transport is created without one
//     and server trust comes from the CA roots added with
//     resip_stack_set_tls_ca_pem(). A non-empty domain REQUIRES a
//     client certificate: resip loads cert_file (or, when it is empty,
//     ~/.sipCerts/domain_cert_<domain>.pem) and THROWS — addTransport
//     fails with -1 — when that file does not exist. So: pass "" for
//     plain server-authenticated TLS, and a real domain + real files
//     only when the app really has a client certificate.
//   cert_file / key_file: client certificate + private key PEM files
//     for a TLS transport (only used when domain is non-empty).
//   passphrase: private-key passphrase ("" = none).
int resip_stack_add_transport(void* stack_handle, int transport, int port,
                              const char* ip, const char* domain,
                              const char* cert_file, const char* key_file,
                              const char* passphrase);

// Add one PEM-encoded CA root certificate (or a bundle) to the stack's
// Security object, so TLS transports trust servers signed by that CA.
// Returns 0 on success, -1 on error, -2 when this build has no TLS.
int resip_stack_set_tls_ca_pem(void* stack_handle, const char* pem);

#ifdef __cplusplus
}
#endif
