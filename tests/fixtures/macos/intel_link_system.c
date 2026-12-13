/* Extra link identities for the Intel guests. No implementation is loaded. */
#define LINK_ONLY(name) int name(void) { return -777; }
LINK_ONLY(_tlv_bootstrap)
LINK_ONLY(_tlv_atexit)
LINK_ONLY(__cxa_guard_acquire)
LINK_ONLY(__cxa_guard_release)
LINK_ONLY(__cxa_guard_abort)
LINK_ONLY(atexit)
LINK_ONLY(_exit)
