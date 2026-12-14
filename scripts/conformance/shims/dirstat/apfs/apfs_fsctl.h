/* Only for Libc's dirstat.c when the private APFS header isn't available.
 * The upstream source guards all its APFS setup with HAS_APFS. Use that
 * guard to compile the independent directory-walk cases. The suite keeps
 * dirstat_flags as BUILD because its APFS setup is missing here. */
#undef HAS_APFS
