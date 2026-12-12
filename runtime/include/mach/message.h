#ifndef ALCHEMY_MACH_MESSAGE_H
#define ALCHEMY_MACH_MESSAGE_H
#include "mach_types.h"
typedef unsigned int mach_msg_bits_t;
typedef natural_t mach_msg_size_t;
typedef natural_t mach_msg_type_number_t;
typedef unsigned int mach_msg_type_name_t;
typedef integer_t mach_msg_id_t;
typedef integer_t mach_msg_option_t;
typedef natural_t mach_msg_timeout_t;
typedef kern_return_t mach_msg_return_t;
typedef struct {
    mach_msg_bits_t msgh_bits;
    mach_msg_size_t msgh_size;
    mach_port_t msgh_remote_port, msgh_local_port, msgh_voucher_port;
    mach_msg_id_t msgh_id;
} mach_msg_header_t;
typedef struct { mach_msg_size_t msgh_trailer_type, msgh_trailer_size; } mach_msg_trailer_t;
#define MACH_MSG_TYPE_MOVE_RECEIVE 16
#define MACH_MSG_TYPE_MOVE_SEND 17
#define MACH_MSG_TYPE_MOVE_SEND_ONCE 18
#define MACH_MSG_TYPE_COPY_SEND 19
#define MACH_MSG_TYPE_MAKE_SEND 20
#define MACH_MSG_TYPE_MAKE_SEND_ONCE 21
#define MACH_MSGH_BITS(remote, local) (((remote) & 31u) | (((local) & 31u) << 8))
#define MACH_MSGH_BITS_REMOTE(bits) ((bits) & 31u)
#define MACH_MSGH_BITS_LOCAL(bits) (((bits) >> 8) & 31u)
#define MACH_MSGH_BITS_COMPLEX 0x80000000u
#define MACH_MSG_TIMEOUT_NONE 0
#define MACH_SEND_MSG 1
#define MACH_RCV_MSG 2
#define MACH_SEND_TIMEOUT 0x10
#define MACH_RCV_TIMEOUT 0x100
#define MACH_MSG_SUCCESS 0
#define MACH_SEND_INVALID_DEST 0x10000003
#define MACH_RCV_TIMED_OUT 0x10004003
#ifdef __cplusplus
extern "C" {
#endif
mach_msg_return_t mach_msg(mach_msg_header_t *, mach_msg_option_t, mach_msg_size_t sendSize,
                           mach_msg_size_t receiveLimit, mach_port_name_t, mach_msg_timeout_t, mach_port_name_t);
mach_msg_return_t mach_msg_send(mach_msg_header_t *);
mach_msg_return_t mach_msg_receive(mach_msg_header_t *);
void mach_msg_destroy(mach_msg_header_t *);
#ifdef __cplusplus
}
#endif
#endif
