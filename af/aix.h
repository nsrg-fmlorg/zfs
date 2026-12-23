/* enough of the AIX headers to parse vfs_aixacl2.c */
#include <stdint.h>
#include <sys/types.h>
typedef union { uint64_t u64; char acl_type[8]; } aix_acl_type_t;
typedef struct { uint32_t num_entries; aix_acl_type_t entries[8]; } aix_acl_types_list_t;
typedef struct { int32_t entryLen; union { uint32_t id; } aceWho; uint32_t aceType, aceFlags, aceMask, flags; } nfs4_ace_int_t;
typedef struct { int32_t aclLength, aclVersion, aclEntryN; nfs4_ace_int_t aclEntry[1]; } nfs4_acl_int_t;
struct acl { uint32_t acl_len; mode_t acl_mode; };
typedef struct acl aixc_acl_t;
struct acl_entry; struct ace_id;
#define ACL_NFS4 1
#define ACL_AIXC 2
#define ACL_ANY 3
#define GET_ACLINFO_ONLY 1
#define SET_ACL 1
#define ACL_V4_SIZ 12
#define NFS4_ACL_INT_STRUCT_VERSION 1
#define ACE4_ID_SPECIAL 1
int aclx_get(char *, uint64_t, aix_acl_type_t *, void *, size_t *, mode_t *);
int aclx_put(char *, uint64_t, aix_acl_type_t, void *, size_t, mode_t);
int aclx_fput(int, uint64_t, aix_acl_type_t, void *, size_t, mode_t);
int aclx_gettypes(char *, aix_acl_types_list_t *, size_t *);
