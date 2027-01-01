#ifndef JNATIVE_LAYOUT_H
#define JNATIVE_LAYOUT_H

#define JN_REF_SHIFT                 3
#define JN_REF_SIZE                  4
#define JN_HEAP_LIMIT_GB             32
#define JN_HEAP_START_GB             4

#define OBJECT_HEADER_SIZE           8
#define OBJECT_CLASS_OFFSET          0
#define OBJECT_RC_OFFSET             4
#define OBJECT_ALIGN                 16

#define JAVA_ARR_KLASS_OFFSET        0
#define JAVA_ARR_RC_OFFSET           4
#define JAVA_ARR_LENGTH_OFFSET       8
#define JAVA_ARR_ELEM_SIZE_OFFSET    12
#define JAVA_ARR_HDR                 16
#define JAVA_ARR_PREFIX              16
#define JAVA_ARR_PREFIX_ARB_OFFSET   8
#define JAVA_ARR_ELEM_MASK           0x000000ff
#define JAVA_ARR_FLAG_PREFIXED       0x40000000
#define JAVA_ARR_FLAG_MANAGED        0x20000000

#define JNATIVE_ELEM_SIZE_BYTE       1
#define JNATIVE_ELEM_SIZE_SHORT      2
#define JNATIVE_ELEM_SIZE_INT        4
#define JNATIVE_ELEM_SIZE_LONG       8
#define JNATIVE_ELEM_SIZE_REFERENCE  4

#define JN_CLASS_OFF_KLASS                   0
#define JN_CLASS_OFF_RC                      4
#define JN_CLASS_OFF_NAME                    8
#define JN_CLASS_OFF_SUPERCLASS_REF          12
#define JN_CLASS_OFF_SUPERCLASS              16
#define JN_CLASS_OFF_INTERFACES              24
#define JN_CLASS_OFF_METHODS                 32
#define JN_CLASS_OFF_FIELDS                  40
#define JN_CLASS_OFF_CONSTRUCTORS            48
#define JN_CLASS_OFF_MODIFIERS               56
#define JN_CLASS_OFF_OBJECT_SIZE             60
#define JN_CLASS_OFF_CNAME                   64
#define JN_CLASS_OFF_VTABLE                  72
#define JN_CLASS_OFF_PRIMITIVE               80
#define JN_CLASS_OFF_CLASS_LOADER            88
#define JN_CLASS_OFF_MODULE                  92
#define JN_CLASS_OFF_COMPONENT_TYPE          96
#define JN_CLASS_OFF_PACKAGE_NAME            100
#define JN_CLASS_OFF_ENUM_CONSTANTS          104
#define JN_CLASS_OFF_ANNOTATION_DATA         108
#define JN_CLASS_OFF_GENERIC_INFO            112
#define JN_CLASS_OFF_REFLECTION_DATA         116
#define JN_CLASS_OFF_CLASS_VALUE_MAP         120
#define JN_CLASS_OFF_ENUM_CONSTANT_DIRECTORY 124
#define JN_CLASS_OFF_RESERVED                128
#define JN_CLASS_RESERVED_SLOTS              16
#define JN_CLASS_SIZE                        192

/* Replaceable code: entry nop, bitcode image for the JIT, code arena. */
#define JN_PATCH_ENTRY_SIZE                  5
#define JN_BITCODE_MAGIC                     0x43424e4a
#define JN_BITCODE_VERSION                   1
#if __SIZEOF_POINTER__ == 4
#define JN_CODE_ARENA_SIZE                   0x4000000     /* the program needs the addresses, too */
#else
#define JN_CODE_ARENA_SIZE                   0x10000000
#endif

/* Hot-reload patch: written by "jnative reload" (PatchBuilder), applied by jnative_runtime/jit/reload.c.
 * Offsets into the header; tables, names, bitcode and an ELF object follow it at the offsets it gives.
 * References to the image are absolute symbols of the object, because the image has fixed addresses. A
 * patch is absolute: it lists every function that differs from the image, so functions missing in it go
 * back to their built code. Symbols are indices into the symbol table of the object, 0 for none.
 *   replaced  u32 entry in the image, symbol, bitcode unit + 1 or 0, 0
 *   added     u32 symbol, class mirror symbol, method name, descriptor, access flags, bitcode unit + 1 or 0
 *   fixup     u32 slot symbol, slot offset, target symbol, target offset
 *   literal   u32 symbol of an interned string
 *   unit      u64 offset, size of deflated bitcode */
#define JN_PATCH_MAGIC                       0x54504e4a
#define JN_PATCH_VERSION                     1
#define JN_PATCH_BUILD_ID                    8
#define JN_PATCH_SIZE                        56
#define JN_PATCH_CONTRACT                    64
#define JN_PATCH_REPLACED_COUNT              68
#define JN_PATCH_ADDED_COUNT                 72
#define JN_PATCH_FIXUP_COUNT                 76
#define JN_PATCH_UNIT_COUNT                  80
#define JN_PATCH_LITERAL_COUNT               84
#define JN_PATCH_REPLACED                    88
#define JN_PATCH_ADDED                       96
#define JN_PATCH_FIXUPS                      104
#define JN_PATCH_UNITS                       112
#define JN_PATCH_LITERALS                    120
#define JN_PATCH_NAMES                       128
#define JN_PATCH_NAMES_SIZE                  136
#define JN_PATCH_OBJECT                      144
#define JN_PATCH_OBJECT_SIZE                 152
#define JN_PATCH_VERIFIED                    160
/* Where the addresses count from if the system can move the program, or 0. */
#define JN_PATCH_IMAGE_BASE                  168
#define JN_PATCH_HEADER_SIZE                 176

#define JN_EXCEPTION_FALLBACK_SIZE           64
#define JN_STRING_FALLBACK_SIZE              24

#define JN_LAYOUT_FIELDS_RUNTIME(X) \
    X(String_value,               "java/lang/String",                 "value") \
    X(String_coder,               "java/lang/String",                 "coder") \
    X(String_hash,                "java/lang/String",                 "hash") \
    X(String_hashIsZero,          "java/lang/String",                 "hashIsZero") \
    X(Throwable_detailMessage,    "java/lang/Throwable",              "detailMessage") \
    X(Throwable_cause,            "java/lang/Throwable",              "cause") \
    X(Throwable_stackTrace,       "java/lang/Throwable",              "stackTrace") \
    X(Reference_referent,         "java/lang/ref/Reference",          "referent") \
    X(FileDescriptor_fd,          "java/io/FileDescriptor",           "fd") \
    X(FileDescriptor_handle,      "java/io/FileDescriptor",           "handle") \
    X(HashMapNode_next,           "java/util/HashMap$Node",           "next") \
    X(ByteArrayInputStream_buf,   "java/io/ByteArrayInputStream",     "buf") \
    X(ByteArrayInputStream_count, "java/io/ByteArrayInputStream",     "count")

#define JN_LAYOUT_FIELDS_LANG(X) \
    X(AtomicReference_value,                 "java/util/concurrent/atomic/AtomicReference",             "value") \
    X(AtomicMarkableReference_pair,          "java/util/concurrent/atomic/AtomicMarkableReference",     "pair") \
    X(Striped64_cellsBusy,                   "java/util/concurrent/atomic/Striped64",                   "cellsBusy") \
    X(Striped64_base,                        "java/util/concurrent/atomic/Striped64",                   "base") \
    X(Striped64Cell_value,                   "java/util/concurrent/atomic/Striped64$Cell",              "value") \
    X(FutureTask_state,                      "java/util/concurrent/FutureTask",                         "state") \
    X(FutureTask_runner,                     "java/util/concurrent/FutureTask",                         "runner") \
    X(FutureTask_waiters,                    "java/util/concurrent/FutureTask",                         "waiters") \
    X(CSLMNode_val,                          "java/util/concurrent/ConcurrentSkipListMap$Node",         "val") \
    X(CSLMNode_next,                         "java/util/concurrent/ConcurrentSkipListMap$Node",         "next") \
    X(CSLMIndex_right,                       "java/util/concurrent/ConcurrentSkipListMap$Index",        "right") \
    X(CSLM_head,                             "java/util/concurrent/ConcurrentSkipListMap",              "head") \
    X(CSLM_adder,                            "java/util/concurrent/ConcurrentSkipListMap",              "adder") \
    X(SharedThreadContainer_closed,          "jdk/internal/vm/SharedThreadContainer",                   "closed") \
    X(SharedThreadContainer_virtualThreads,  "jdk/internal/vm/SharedThreadContainer",                   "virtualThreads") \
    X(CLQNode_item,                          "java/util/concurrent/ConcurrentLinkedQueue$Node",         "item") \
    X(CLQNode_next,                          "java/util/concurrent/ConcurrentLinkedQueue$Node",         "next") \
    X(CLQ_head,                              "java/util/concurrent/ConcurrentLinkedQueue",              "head") \
    X(CLQ_tail,                              "java/util/concurrent/ConcurrentLinkedQueue",              "tail") \
    X(LTQ_head,                              "java/util/concurrent/LinkedTransferQueue",                "head") \
    X(LTQ_tail,                              "java/util/concurrent/LinkedTransferQueue",                "tail") \
    X(LTQ_sweepVotes,                        "java/util/concurrent/LinkedTransferQueue",                "sweepVotes") \
    X(LTQNode_item,                          "java/util/concurrent/LinkedTransferQueue$Node",           "item") \
    X(LTQNode_next,                          "java/util/concurrent/LinkedTransferQueue$Node",           "next") \
    X(LTQDualNode_item,                      "java/util/concurrent/LinkedTransferQueue$DualNode",       "item") \
    X(LTQDualNode_next,                      "java/util/concurrent/LinkedTransferQueue$DualNode",       "next") \
    X(ForEachOrderedTask_leftPredecessor,    "java/util/stream/ForEachOps$ForEachOrderedTask",          "leftPredecessor") \
    X(CompletableFuture_result,              "java/util/concurrent/CompletableFuture",                  "result") \
    X(CompletableFuture_stack,               "java/util/concurrent/CompletableFuture",                  "stack") \
    X(CFCompletion_next,                     "java/util/concurrent/CompletableFuture$Completion",       "next") \
    X(Socket_state,                          "java/net/Socket",                                         "state") \
    X(AbstractSelector_closed,               "java/nio/channels/spi/AbstractSelector",                  "closed") \
    X(HashMapNode_hash,                      "java/util/HashMap$Node",                                  "hash") \
    X(HashMapNode_key,                       "java/util/HashMap$Node",                                  "key") \
    X(HashMapNode_value,                     "java/util/HashMap$Node",                                  "value") \
    X(HashMap_table,                         "java/util/HashMap",                                       "table") \
    X(HashMap_size,                          "java/util/HashMap",                                       "size") \
    X(HashMap_modCount,                      "java/util/HashMap",                                       "modCount") \
    X(HashMap_threshold,                     "java/util/HashMap",                                       "threshold") \
    X(HashMap_loadFactor,                    "java/util/HashMap",                                       "loadFactor") \
    X(CHMNode_hash,                          "java/util/concurrent/ConcurrentHashMap$Node",             "hash") \
    X(CHMNode_key,                           "java/util/concurrent/ConcurrentHashMap$Node",             "key") \
    X(CHMNode_val,                           "java/util/concurrent/ConcurrentHashMap$Node",             "val") \
    X(CHMNode_next,                          "java/util/concurrent/ConcurrentHashMap$Node",             "next") \
    X(CHM_table,                             "java/util/concurrent/ConcurrentHashMap",                  "table") \
    X(CHM_sizeCtl,                           "java/util/concurrent/ConcurrentHashMap",                  "sizeCtl") \
    X(Properties_loadFactor,                 "java/util/Properties",                                    "loadFactor") \
    X(Properties_map,                        "java/util/Properties",                                    "map") \
    X(ConstantPool_constantPoolOop,          "jdk/internal/reflect/ConstantPool",                       "constantPoolOop") \
    X(Boolean_value,                           "java/lang/Boolean", "value") \
    X(Byte_value,                              "java/lang/Byte", "value") \
    X(Character_value,                         "java/lang/Character", "value") \
    X(Short_value,                             "java/lang/Short", "value") \
    X(Integer_value,                           "java/lang/Integer", "value") \
    X(Long_value,                              "java/lang/Long", "value") \
    X(Float_value,                             "java/lang/Float", "value") \
    X(Double_value,                            "java/lang/Double", "value") \
    X(FieldAccessorImpl_field,                 "jdk/internal/reflect/FieldAccessorImpl", "field") \
    X(MemorySessionImpl_state,                 "jdk/internal/foreign/MemorySessionImpl", "state") \
    X(MemberName_clazz,                        "java/lang/invoke/MemberName", "clazz") \
    X(MemberName_name,                         "java/lang/invoke/MemberName", "name") \
    X(MemberName_type,                         "java/lang/invoke/MemberName", "type") \
    X(MemberName_flags,                        "java/lang/invoke/MemberName", "flags") \
    X(MemberName_resolution,                   "java/lang/invoke/MemberName", "resolution") \
    X(CallSite_target,                         "java/lang/invoke/CallSite", "target")

#define JN_LAYOUT_FIELDS_OTHER(X) \
    X(Buffer_address,                          "java/nio/Buffer", "address") \
    X(FileInputStream_fd,                      "java/io/FileInputStream", "fd") \
    X(FileOutputStream_fd,                     "java/io/FileOutputStream", "fd") \
    X(RandomAccessFile_fd,                     "java/io/RandomAccessFile", "fd") \
    X(File_path,                               "java/io/File", "path") \
    X(Inet6Address_holder6,                    "java/net/Inet6Address", "holder6") \
    X(Inet6AddressHolder_scope_id,             "java/net/Inet6Address$Inet6AddressHolder", "scope_id") \
    X(Inet6AddressHolder_scope_id_set,         "java/net/Inet6Address$Inet6AddressHolder", "scope_id_set") \
    X(Inet6AddressHolder_scope_ifname,         "java/net/Inet6Address$Inet6AddressHolder", "scope_ifname") \
    X(Inet6AddressHolder_scope_ifname_set,     "java/net/Inet6Address$Inet6AddressHolder", "scope_ifname_set") \
    X(IocpCompletionStatus_error,              "sun/nio/ch/Iocp$CompletionStatus", "error") \
    X(IocpCompletionStatus_bytesTransferred,   "sun/nio/ch/Iocp$CompletionStatus", "bytesTransferred") \
    X(IocpCompletionStatus_completionKey,      "sun/nio/ch/Iocp$CompletionStatus", "completionKey") \
    X(IocpCompletionStatus_overlapped,         "sun/nio/ch/Iocp$CompletionStatus", "overlapped") \
    X(NetworkInterface_name,                   "java/net/NetworkInterface", "name") \
    X(NetworkInterface_displayName,            "java/net/NetworkInterface", "displayName") \
    X(NetworkInterface_index,                  "java/net/NetworkInterface", "index") \
    X(NetworkInterface_addrs,                  "java/net/NetworkInterface", "addrs") \
    X(NetworkInterface_bindings,               "java/net/NetworkInterface", "bindings") \
    X(NetworkInterface_childs,                 "java/net/NetworkInterface", "childs") \
    X(TimeZone_ID,                             "java/util/TimeZone", "ID") \
    X(ZoneInfo_rawOffset,                      "sun/util/calendar/ZoneInfo", "rawOffset") \
    X(TzdbZoneRulesProvider_regionIds,         "java/time/zone/TzdbZoneRulesProvider", "regionIds") \
    X(TzdbZoneRulesProvider_versionId,         "java/time/zone/TzdbZoneRulesProvider", "versionId")

#define JN_LAYOUT_FIELDS(X) \
    JN_LAYOUT_FIELDS_RUNTIME(X) \
    JN_LAYOUT_FIELDS_LANG(X) \
    JN_LAYOUT_FIELDS_OTHER(X)

#ifndef JN_LAYOUT_NO_C

enum {
#define JN_LAYOUT_ENUM(sym, cls, field) JN_FIELD_##sym,
    JN_LAYOUT_FIELDS(JN_LAYOUT_ENUM)
#undef JN_LAYOUT_ENUM
    JN_FIELD_COUNT
};

extern int __jnative_layout_cache[];
int __jnative_layout_offset(int id);

#define JN_OFF(sym) \
    (__jnative_layout_cache[JN_FIELD_##sym] != 0 \
        ? __jnative_layout_cache[JN_FIELD_##sym] \
        : __jnative_layout_offset(JN_FIELD_##sym))

#define FD_OFFSET JN_OFF(FileDescriptor_fd)

#endif

#endif
