#ifndef ALCHEMY_MACH_VM_INHERIT_H
#define ALCHEMY_MACH_VM_INHERIT_H
typedef unsigned int vm_inherit_t;
#define VM_INHERIT_SHARE 0
#define VM_INHERIT_COPY 1
#define VM_INHERIT_NONE 2
#define VM_INHERIT_DEFAULT VM_INHERIT_COPY
#endif
