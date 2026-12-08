// SIP transport C API — see resipsip_stack.h (fake-hunt Phase 2, F1/F2).
#include "resipsip_stack.h"

#include "rutil/Data.hxx"
#include "resip/stack/SipStack.hxx"
#ifdef USE_SSL
#include "resip/stack/ssl/Security.hxx"
#endif

extern "C" int resip_stack_add_transport(void* stack_handle, int transport,
                                         int port, const char* ip,
                                         const char* domain,
                                         const char* cert_file,
                                         const char* key_file,
                                         const char* passphrase)
{
    resip::SipStack* stack = reinterpret_cast<resip::SipStack*>(stack_handle);
    if (!stack || port < 0) return -1;
    try {
        resip::TransportType type;
        switch (transport) {
            case 0: type = resip::UDP; break;
            case 1: type = resip::TCP; break;
            case 2:
#ifdef USE_SSL
                type = resip::TLS;
                break;
#else
                return -2;  // TLS requested, this build has no TLS support
#endif
            default: return -1;
        }
        // The exact call the host tests already use (watch_test.c:71-72,
        // presence_test.c:317), extended with the TLS arguments
        // (domain / cert / key / passphrase) that SipStack::addTransport
        // takes for a TLS transport. Empty strings = defaults.
        stack->addTransport(type, port, resip::V4, resip::StunDisabled,
                            resip::Data(ip ? ip : ""),
                            resip::Data(domain ? domain : ""),
                            resip::Data(passphrase ? passphrase : ""),
                            resip::SecurityTypes::DynamicTLS, 0,
                            resip::Data(cert_file ? cert_file : ""),
                            resip::Data(key_file ? key_file : ""));
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_stack_set_tls_ca_pem(void* stack_handle, const char* pem)
{
    resip::SipStack* stack = reinterpret_cast<resip::SipStack*>(stack_handle);
    if (!stack || !pem || !*pem) return -1;
#ifdef USE_SSL
    try {
        resip::Security* security = stack->getSecurity();
        if (!security) return -1;
        security->addRootCertPEM(resip::Data(pem));
        return 0;
    } catch (...) {
        return -1;
    }
#else
    return -2;  // no TLS support in this build
#endif
}
