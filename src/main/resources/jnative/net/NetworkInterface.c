#define _GNU_SOURCE

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0600
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <iphlpapi.h>
#  include <ipifcons.h>
#  include <windows.h>
#  include <winnls.h>
#  include <io.h>

static const char* adapter_label(PIP_ADAPTER_ADDRESSES p,
                                 char* buf, size_t buf_size) {
    if (p->FriendlyName != NULL && p->FriendlyName[0] != 0) {
        int n = WideCharToMultiByte(CP_UTF8, 0, p->FriendlyName, -1,
                                    buf, (int)buf_size, NULL, NULL);
        if (n > 0) return buf;
    }
    return p->AdapterName ? p->AdapterName : "";
}
#else
#  include <unistd.h>
#  include <stdio.h>
#  include <stdlib.h>
#  include <string.h>
#  include <errno.h>
#  include <net/if.h>
#  include <net/if_arp.h>
#  include <ifaddrs.h>
#  include <sys/ioctl.h>
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#endif

#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"

static void* gv_java_net_NetworkInterface_name_0;
static void* gv_java_net_NetworkInterface_displayName_0;
static void* gv_java_net_NetworkInterface_index_0;
static void* gv_java_net_NetworkInterface_addrs_0;
static void* gv_java_net_NetworkInterface_bindings_0;
static void* gv_java_net_NetworkInterface_childs_0;

/* ============================================================================
 *  Helpers shared by both platforms.
 * ========================================================================== */

static void ni_set_static(void** slot, void* v) {
    void* old = *slot;
    __jnative_rc_inc(v);
    *slot = v;
    __jnative_rc_dec(old);
}

static void* make_java_string_array(int count, char** strings) {
    void* arr = jnative_ref_array_of_class(NULL, count, "[Ljava/lang/String;");
    if (!arr) return NULL;
    for (int i = 0; i < count; i++) {
        jn_arr_put(arr, i, strings[i] ? __jnative_make_string_obj(strings[i], (int32_t)strlen(strings[i])) : NULL);
        __jnative_ref_acquire(arr, jn_arr_get(arr, i));
    }
    return arr;
}

static void set_all_empty(void) {
    ni_set_static(&gv_java_net_NetworkInterface_name_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_displayName_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_index_0, jnative_int_array(NULL, 0));
    ni_set_static(&gv_java_net_NetworkInterface_addrs_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_bindings_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_childs_0, jnative_empty_ref_array());
}

static void* make_iface_inet_address(struct sockaddr* sa, void* iface) {
    if (sa->sa_family == AF_INET) {
        return jnative_make_inet_address((const uint8_t*)&((struct sockaddr_in*)sa)->sin_addr, 4, NULL);
    }
    struct sockaddr_in6* sin6 = (struct sockaddr_in6*)sa;
    void* ia = jnative_make_inet_address(sin6->sin6_addr.s6_addr, 16, NULL);
    if (!ia || sin6->sin6_scope_id == 0) return ia;
    if (JN_OFF(Inet6Address_holder6) < 0 || JN_OFF(Inet6AddressHolder_scope_id) < 0
            || JN_OFF(Inet6AddressHolder_scope_id_set) < 0) return ia;
    void* holder6 = JN_FIELD_REF(ia, JN_OFF(Inet6Address_holder6));
    if (!holder6) return ia;
    *(int32_t*)((char*)holder6 + JN_OFF(Inet6AddressHolder_scope_id)) = (int32_t)sin6->sin6_scope_id;
    *(int8_t*)((char*)holder6 + JN_OFF(Inet6AddressHolder_scope_id_set)) = 1;
    if (JN_OFF(Inet6AddressHolder_scope_ifname) < 0 || JN_OFF(Inet6AddressHolder_scope_ifname_set) < 0)
        return ia;
    void* old_sif = JN_FIELD_REF(holder6, JN_OFF(Inet6AddressHolder_scope_ifname));
    __jnative_ref_acquire_at(holder6, (char*)holder6 + JN_OFF(Inet6AddressHolder_scope_ifname), iface);
    JN_SET_FIELD_REF(holder6, JN_OFF(Inet6AddressHolder_scope_ifname), iface);
    __jnative_ref_release_at(holder6, (char*)holder6 + JN_OFF(Inet6AddressHolder_scope_ifname), old_sif);
    *(int8_t*)((char*)holder6 + JN_OFF(Inet6AddressHolder_scope_ifname_set)) = 1;
    return ia;
}

#if defined(_WIN32)
static int ni_valid_unicast(PIP_ADAPTER_UNICAST_ADDRESS a) {
    struct sockaddr* sa = a->Address.lpSockaddr;
    if (!sa || a->DadState == IpDadStateDuplicate || a->DadState == IpDadStateInvalid
            || a->DadState == IpDadStateTentative) return 0;
    return (sa->sa_family == AF_INET && a->Address.iSockaddrLength >= (int)sizeof(struct sockaddr_in))
        || (sa->sa_family == AF_INET6 && a->Address.iSockaddrLength >= (int)sizeof(struct sockaddr_in6));
}

static PIP_ADAPTER_ADDRESSES ni_snapshot(void) {
    ULONG size = 15000;
    PIP_ADAPTER_ADDRESSES list = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        list = malloc(size);
        if (!list) break;
        ULONG status = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST |
            GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, list, &size);
        if (status == NO_ERROR) break;
        free(list);
        list = NULL;
        if (status != ERROR_BUFFER_OVERFLOW) break;
    }
    return list;
}

static void* collect_iface_addrs(int32_t index, void* iface, PIP_ADAPTER_ADDRESSES list) {
    void* arr = NULL;
    for (PIP_ADAPTER_ADDRESSES p = list; p; p = p->Next) {
        if ((int32_t)(p->IfIndex ? p->IfIndex : p->Ipv6IfIndex) != index) continue;
        int n = 0;
        for (PIP_ADAPTER_UNICAST_ADDRESS a = p->FirstUnicastAddress; a; a = a->Next)
            if (ni_valid_unicast(a)) n++;
        void** items = n ? calloc((size_t)n, sizeof(void*)) : NULL;
        int used = 0;
        for (PIP_ADAPTER_UNICAST_ADDRESS a = p->FirstUnicastAddress; items && a; a = a->Next) {
            if (!ni_valid_unicast(a)) continue;
            void* addr = make_iface_inet_address(a->Address.lpSockaddr, iface);
            if (addr) items[used++] = addr;
        }
        arr = jnative_ref_array_of_class(items, used, "[Ljava/net/InetAddress;");
        free(items);
        break;
    }
    return arr ? arr : jnative_empty_ref_array();
}
#else
static void* ni_snapshot(void) {
    struct ifaddrs* list = NULL;
    return getifaddrs(&list) == 0 ? list : NULL;
}
static void* collect_iface_addrs(const char* name, void* iface, struct ifaddrs* ifaddr) {

    int count = 0;
    for (struct ifaddrs* ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr && ifa->ifa_name && strcmp(ifa->ifa_name, name) == 0
            && (ifa->ifa_addr->sa_family == AF_INET || ifa->ifa_addr->sa_family == AF_INET6)) count++;
    }
    void** items = count ? (void**)calloc((size_t)count, sizeof(void*)) : NULL;
    int n = 0;
    for (struct ifaddrs* ifa = ifaddr; items && ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || !ifa->ifa_name || strcmp(ifa->ifa_name, name) != 0) continue;
        if (ifa->ifa_addr->sa_family != AF_INET && ifa->ifa_addr->sa_family != AF_INET6) continue;
        void* ia = make_iface_inet_address(ifa->ifa_addr, iface);
        if (ia) items[n++] = ia;
    }
    void* arr = jnative_ref_array_of_class(items, n, "[Ljava/net/InetAddress;");
    free(items);
    return arr ? arr : jnative_empty_ref_array();
}
#endif

static void ni_release_snapshot(void* list) {
#if defined(_WIN32)
    free(list);
#else
    if (list) freeifaddrs(list);
#endif
}

static void* allocate_network_interface(void* name, void* display_name, int32_t index, void* list) {
    ReflectionClass* ni_cls = jnative_class_by_name("java/net/NetworkInterface");
    if (!ni_cls) return NULL;
    int size = ni_cls->object_size > 0 ? ni_cls->object_size : 64;
    void* obj = __jnative_obj_alloc((size_t)size);
    if (!obj) return NULL;
    void* vt = jnative_lookup_class_vtable(ni_cls);
    if (!vt) { __jnative_obj_free(obj); return NULL; }
    jn_obj_set_class(obj, vt);
    JN_SET_FIELD_REF(obj, JN_OFF(NetworkInterface_name), name);
    __jnative_ref_acquire_at(obj, (char*)obj + JN_OFF(NetworkInterface_name), JN_FIELD_REF(obj, JN_OFF(NetworkInterface_name)));
    JN_SET_FIELD_REF(obj, JN_OFF(NetworkInterface_displayName), display_name);
    __jnative_ref_acquire_at(obj, (char*)obj + JN_OFF(NetworkInterface_displayName), JN_FIELD_REF(obj, JN_OFF(NetworkInterface_displayName)));
    *(int32_t*)((char*)obj + JN_OFF(NetworkInterface_index)) = index;
#if defined(_WIN32)
    JN_SET_FIELD_REF(obj, JN_OFF(NetworkInterface_addrs), collect_iface_addrs(index, obj, list));
#else
    const char* label = __jnative_read_string_bytes(name, NULL);
    JN_SET_FIELD_REF(obj, JN_OFF(NetworkInterface_addrs), collect_iface_addrs(label, obj, list));
#endif
    __jnative_ref_acquire_at(obj, (char*)obj + JN_OFF(NetworkInterface_addrs), JN_FIELD_REF(obj, JN_OFF(NetworkInterface_addrs)));
    JN_SET_FIELD_REF(obj, JN_OFF(NetworkInterface_bindings), jnative_empty_ref_array());
    __jnative_ref_acquire_at(obj, (char*)obj + JN_OFF(NetworkInterface_bindings), JN_FIELD_REF(obj, JN_OFF(NetworkInterface_bindings)));
    JN_SET_FIELD_REF(obj, JN_OFF(NetworkInterface_childs), jnative_empty_ref_array());
    __jnative_ref_acquire_at(obj, (char*)obj + JN_OFF(NetworkInterface_childs), JN_FIELD_REF(obj, JN_OFF(NetworkInterface_childs)));
    return obj;
}

/* ============================================================================
 *  init — enumerate local interfaces.
 * ========================================================================== */

void __jnative_fn_java_net_NetworkInterface_init___V(void) {

#if defined(_WIN32)

    ULONG size = 15000;
    PIP_ADAPTER_ADDRESSES addrs = NULL;

    for (int attempt = 0; attempt < 3; attempt++) {
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(size);
        if (!addrs) { set_all_empty(); return; }
        ULONG rc = GetAdaptersAddresses(
            AF_UNSPEC,
            GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_SKIP_ANYCAST
                | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            NULL, addrs, &size);
        if (rc == NO_ERROR) break;
        free(addrs);
        addrs = NULL;
        if (rc != ERROR_BUFFER_OVERFLOW) { set_all_empty(); return; }
    }
    if (!addrs) { set_all_empty(); return; }

    int count = 0;
    for (PIP_ADAPTER_ADDRESSES p = addrs; p; p = p->Next) {
        if (p->AdapterName && p->AdapterName[0]) count++;
    }
    if (count == 0) { free(addrs); set_all_empty(); return; }

    char** names = (char**)calloc((size_t)count, sizeof(char*));
    char** display = (char**)calloc((size_t)count, sizeof(char*));
    int32_t* indices = (int32_t*)calloc((size_t)count, sizeof(int32_t));
    if (!names || !display || !indices) {
        free(names); free(display); free(indices); free(addrs);
        set_all_empty(); return;
    }

    int i = 0;
    for (PIP_ADAPTER_ADDRESSES p = addrs; p && i < count; p = p->Next) {
        if (!p->AdapterName || !p->AdapterName[0]) continue;
        /* FriendlyName is the human-readable label (e.g. "Ethernet").
         * AdapterName is the GUID. We use FriendlyName for both the
         * Java-level name and displayName, matching the POSIX path
         * (where ifa_name is a single label that serves both). */
        char label_buf[256];
        const char* label = adapter_label(p, label_buf, sizeof(label_buf));
        names[i]   = strdup(label);
        display[i] = strdup(label);
        indices[i] = (int32_t)(p->IfIndex ? p->IfIndex : p->Ipv6IfIndex);
        i++;
    }
    count = i;

    /* Stable insertion-sort by IfIndex — same order the POSIX path uses. */
    for (int a = 1; a < count; a++) {
        int32_t k = indices[a];
        char* kn = names[a];
        char* kd = display[a];
        int b = a - 1;
        while (b >= 0 && indices[b] > k) {
            indices[b+1] = indices[b];
            names[b+1]   = names[b];
            display[b+1] = display[b];
            b--;
        }
        indices[b+1] = k;
        names[b+1]   = kn;
        display[b+1] = kd;
    }

    ni_set_static(&gv_java_net_NetworkInterface_name_0, make_java_string_array(count, names));
    ni_set_static(&gv_java_net_NetworkInterface_displayName_0, make_java_string_array(count, display));
    ni_set_static(&gv_java_net_NetworkInterface_index_0, jnative_int_array(indices, count));
    ni_set_static(&gv_java_net_NetworkInterface_addrs_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_bindings_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_childs_0, jnative_empty_ref_array());

    for (int k = 0; k < count; k++) { free(names[k]); free(display[k]); }
    free(names); free(display); free(indices); free(addrs);

#else /* POSIX */

    struct ifaddrs* ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0) { set_all_empty(); return; }

    char** names = NULL; char** display = NULL; int32_t* indices = NULL;
    int count = 0, capacity = 0;

    for (struct ifaddrs* ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name) continue;
        int dup = 0;
        for (int k = 0; k < count; k++) if (strcmp(names[k], ifa->ifa_name) == 0) { dup = 1; break; }
        if (dup) continue;

        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            char** nn = malloc((size_t)capacity * sizeof(*nn));
            char** dn = malloc((size_t)capacity * sizeof(*dn));
            int32_t* ix = malloc((size_t)capacity * sizeof(*ix));
            if (!nn || !dn || !ix) {
                free(nn); free(dn); free(ix);
                for (int k = 0; k < count; k++) { free(names[k]); free(display[k]); }
                free(names); free(display); free(indices);
                freeifaddrs(ifaddr); set_all_empty(); return;
            }
            if (count) {
                memcpy(nn, names, (size_t)count * sizeof(*nn));
                memcpy(dn, display, (size_t)count * sizeof(*dn));
                memcpy(ix, indices, (size_t)count * sizeof(*ix));
            }
            free(names); free(display); free(indices);
            names = nn; display = dn; indices = ix;
        }
        names[count]   = strdup(ifa->ifa_name);
        display[count] = strdup(ifa->ifa_name);
        indices[count] = (int32_t)if_nametoindex(ifa->ifa_name);
        if (!names[count] || !display[count]) {
            free(names[count]); free(display[count]);
            for (int k = 0; k < count; k++) { free(names[k]); free(display[k]); }
            free(names); free(display); free(indices);
            freeifaddrs(ifaddr); set_all_empty(); return;
        }
        count++;
    }
    freeifaddrs(ifaddr);

    for (int a = 1; a < count; a++) {
        int32_t k = indices[a];
        char* kn = names[a]; char* kd = display[a];
        int b = a - 1;
        while (b >= 0 && indices[b] > k) {
            indices[b+1] = indices[b]; names[b+1] = names[b]; display[b+1] = display[b]; b--;
        }
        indices[b+1] = k; names[b+1] = kn; display[b+1] = kd;
    }

    ni_set_static(&gv_java_net_NetworkInterface_name_0, make_java_string_array(count, names));
    ni_set_static(&gv_java_net_NetworkInterface_displayName_0, make_java_string_array(count, display));
    ni_set_static(&gv_java_net_NetworkInterface_index_0, jnative_int_array(indices, count));
    ni_set_static(&gv_java_net_NetworkInterface_addrs_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_bindings_0, jnative_empty_ref_array());
    ni_set_static(&gv_java_net_NetworkInterface_childs_0, jnative_empty_ref_array());

    for (int k = 0; k < count; k++) { free(names[k]); free(display[k]); }
    free(names); free(display); free(indices);

#endif
}

/* ============================================================================
 *  getByName0
 * ========================================================================== */

void* __jnative_fn_java_net_NetworkInterface_getByName0__Ljava_lang_String__Ljava_net_NetworkInterface_(
        void* name_str)
{
    if (!name_str) { __jnative_throw_null_pointer_exception(); return NULL; }

    int32_t req_len = 0;
    const char* req = __jnative_read_string_bytes(name_str, &req_len);
    if (!req || req_len <= 0) return NULL;

    if (gv_java_net_NetworkInterface_name_0 == NULL) __jnative_fn_java_net_NetworkInterface_init___V();
    void* namesArr   = gv_java_net_NetworkInterface_name_0;
    void* displayArr = gv_java_net_NetworkInterface_displayName_0;
    void* indicesArr = gv_java_net_NetworkInterface_index_0;
    if (!namesArr || !displayArr || !indicesArr) return NULL;

    int32_t count = jnative_array_length(namesArr);
    if (count <= 0) return NULL;

    jn_ref_t* nameSlots    = jn_arr_slots(namesArr);
    jn_ref_t* displaySlots = jn_arr_slots(displayArr);
    int32_t* idxSlots   = (int32_t*)jnative_array_data(indicesArr);

    for (int32_t i = 0; i < count; i++) {
        // A non-ASCII conversion can rotate the thread-local UTF-8 ring.
        req = __jnative_read_string_bytes(name_str, &req_len);
        int32_t cur_len = 0;
        const char* cur = jn_decode(nameSlots[i])
            ? __jnative_read_string_bytes(jn_decode(nameSlots[i]), &cur_len)
            : NULL;
        if (req && cur && cur_len == req_len && memcmp(cur, req, (size_t)req_len) == 0) {
            void* list = ni_snapshot();
            void* result = allocate_network_interface(jn_decode(nameSlots[i]), jn_decode(displaySlots[i]), idxSlots[i], list);
            ni_release_snapshot(list);
            return result;
        }
    }
    return NULL;
}

/* ============================================================================
 *  getAll
 * ========================================================================== */

void* __jnative_fn_java_net_NetworkInterface_getAll____Ljava_net_NetworkInterface_(void) {
    if (gv_java_net_NetworkInterface_name_0 == NULL) __jnative_fn_java_net_NetworkInterface_init___V();
    void* namesArr   = gv_java_net_NetworkInterface_name_0;
    void* displayArr = gv_java_net_NetworkInterface_displayName_0;
    void* indicesArr = gv_java_net_NetworkInterface_index_0;
    if (!namesArr || !displayArr || !indicesArr) return jnative_empty_ref_array();

    int32_t count = jnative_array_length(namesArr);
    if (count <= 0) return jnative_empty_ref_array();

    jn_ref_t* nameSlots    = jn_arr_slots(namesArr);
    jn_ref_t* displaySlots = jn_arr_slots(displayArr);
    int32_t* idxSlots   = (int32_t*)jnative_array_data(indicesArr);

    void* arr = jnative_ref_array_of_class(NULL, count,
                                            "[Ljava/net/NetworkInterface;");
    if (!arr) return jnative_empty_ref_array();
    void* list = ni_snapshot();
    for (int32_t i = 0; i < count; i++) {
        jn_arr_put(arr, i, allocate_network_interface(jn_decode(nameSlots[i]), jn_decode(displaySlots[i]), idxSlots[i], list));
        __jnative_ref_acquire(arr, jn_arr_get(arr, i));
    }
    ni_release_snapshot(list);
    return arr;
}

/* ============================================================================
 *  isLoopback0
 * ========================================================================== */

enum NiQuery { NI_UP, NI_LOOPBACK, NI_P2P, NI_MULTICAST, NI_MTU };

static int32_t ni_query(void* name, int32_t index, enum NiQuery query) {
    if (!name) { __jnative_throw_null_pointer_exception(); return 0; }
    int32_t result = query == NI_MTU ? -1 : 0;
#if defined(_WIN32)
    PIP_ADAPTER_ADDRESSES list = ni_snapshot();
    for (PIP_ADAPTER_ADDRESSES p = list; p; p = p->Next) {
        if ((int32_t)(p->IfIndex ? p->IfIndex : p->Ipv6IfIndex) != index) continue;
        switch (query) {
            case NI_UP: result = p->OperStatus == IfOperStatusUp; break;
            case NI_LOOPBACK: result = p->IfType == IF_TYPE_SOFTWARE_LOOPBACK; break;
            case NI_P2P: result = p->IfType == IF_TYPE_PPP || p->IfType == IF_TYPE_SLIP; break;
            case NI_MULTICAST: result = (p->Flags & IP_ADAPTER_NO_MULTICAST) == 0; break;
            case NI_MTU: result = (int32_t)p->Mtu; break;
        }
        break;
    }
    free(list);
#else
    (void)index;
    int32_t len = 0;
    const char* label = __jnative_read_string_bytes(name, &len);
    if (!label || len <= 0 || (size_t)len >= IFNAMSIZ) return result;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return result;
    struct ifreq req = {0};
    memcpy(req.ifr_name, label, (size_t)len);
    if (query == NI_MTU) {
        if (ioctl(fd, SIOCGIFMTU, &req) == 0) result = req.ifr_mtu;
    } else if (ioctl(fd, SIOCGIFFLAGS, &req) == 0) {
        int mask = query == NI_UP ? (IFF_UP | IFF_RUNNING) :
                   query == NI_LOOPBACK ? IFF_LOOPBACK :
                   query == NI_P2P ? IFF_POINTOPOINT : IFF_MULTICAST;
        result = (req.ifr_flags & mask) == mask;
    }
    close(fd);
#endif
    return result;
}

int32_t __jnative_fn_java_net_NetworkInterface_isUp0__Ljava_lang_String_I_Z(void* name, int32_t index) {
    return ni_query(name, index, NI_UP);
}

int32_t __jnative_fn_java_net_NetworkInterface_isLoopback0__Ljava_lang_String_I_Z(void* name, int32_t index) {
    return ni_query(name, index, NI_LOOPBACK);
}

int32_t __jnative_fn_java_net_NetworkInterface_isP2P0__Ljava_lang_String_I_Z(void* name, int32_t index) {
    return ni_query(name, index, NI_P2P);
}

int32_t __jnative_fn_java_net_NetworkInterface_supportsMulticast0__Ljava_lang_String_I_Z(void* name, int32_t index) {
    return ni_query(name, index, NI_MULTICAST);
}

int32_t __jnative_fn_java_net_NetworkInterface_getMTU0__Ljava_lang_String_I_I(void* name, int32_t index) {
    return ni_query(name, index, NI_MTU);
}

/* ============================================================================
 *  getMacAddr0
 * ========================================================================== */

void* __jnative_fn_java_net_NetworkInterface_getMacAddr0___BLjava_lang_String_I__B(
        void* in_addr, void* ifname_str, int32_t index)
{
    (void)in_addr;
    if (!ifname_str) { __jnative_throw_null_pointer_exception(); return NULL; }

#if defined(_WIN32)
    PIP_ADAPTER_ADDRESSES list = ni_snapshot();
    void* result = NULL;
    for (PIP_ADAPTER_ADDRESSES p = list; p; p = p->Next) {
        if ((int32_t)(p->IfIndex ? p->IfIndex : p->Ipv6IfIndex) != index) continue;
        ULONG n = p->PhysicalAddressLength;
        if (n > sizeof(p->PhysicalAddress)) break;
        for (ULONG i = 0; i < n; ++i) {
            if (!p->PhysicalAddress[i]) continue;
            result = jnative_byte_array(p->PhysicalAddress, (int32_t)n);
            break;
        }
        break;
    }
    free(list);
    return result;
#else
    int32_t name_len = 0;
    const char* ifname = __jnative_read_string_bytes(ifname_str, &name_len);
    if (!ifname || name_len <= 0) return NULL;

    if ((size_t)name_len >= IFNAMSIZ) return NULL;

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return NULL;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, ifname, (size_t)name_len);
    if (ioctl(sock, SIOCGIFHWADDR, &ifr) < 0) { close(sock); return NULL; }
    close(sock);

    const unsigned char* mac = (const unsigned char*)ifr.ifr_hwaddr.sa_data;
    int all_zero = 1;
    for (int k = 0; k < 6; k++) if (mac[k]) { all_zero = 0; break; }
    if (all_zero) return jnative_byte_array(NULL, 0);
    return jnative_byte_array(mac, 6);

#endif
}

/* ============================================================================
 *  boundInetAddress0
 * ========================================================================== */

static int32_t ni_index_for_address(void* addr)
{
    if (!addr) return 0;

    int holder_off = jnative_field_offset(jnative_class_by_name("java/net/InetAddress"), "holder");
    ReflectionClass* hc = jnative_class_by_name("java/net/InetAddress$InetAddressHolder");
    int family_off = jnative_field_offset(hc, "family");
    if (holder_off < 0 || family_off < 0) return 0;
    void* holder = JN_FIELD_REF(addr, holder_off);
    if (!holder) return 0;
    int family = *(int32_t*)((char*)holder + family_off);
    struct in_addr  v4;
    struct in6_addr v6;
    int is_v4 = family == 1, is_v6 = family == 2;
    unsigned scope = 0;
    if (is_v4) {
        int off = jnative_field_offset(hc, "address");
        if (off < 0) return 0;
        v4.s_addr = htonl(*(uint32_t*)((char*)holder + off));
    } else if (is_v6) {
        int off = jnative_field_offset(jnative_class_by_name("java/net/Inet6Address$Inet6AddressHolder"), "ipaddress");
        if (off < 0 || JN_OFF(Inet6Address_holder6) < 0) return 0;
        void* h6 = JN_FIELD_REF(addr, JN_OFF(Inet6Address_holder6));
        void* bytes = h6 ? JN_FIELD_REF(h6, off) : NULL;
        if (!bytes || jnative_array_length(bytes) != 16) return 0;
        if (JN_OFF(Inet6AddressHolder_scope_id) >= 0)
            scope = *(uint32_t*)((char*)h6 + JN_OFF(Inet6AddressHolder_scope_id));
        memcpy(&v6, jnative_array_data(bytes), 16);
    } else return 0;

    int32_t found = 0;
#if defined(_WIN32)
    PIP_ADAPTER_ADDRESSES list = ni_snapshot();
    for (PIP_ADAPTER_ADDRESSES p = list; p && !found; p = p->Next) {
        if (scope && scope != p->Ipv6IfIndex) continue;
        for (PIP_ADAPTER_UNICAST_ADDRESS a = p->FirstUnicastAddress; a; a = a->Next) {
            if (!ni_valid_unicast(a)) continue;
            struct sockaddr* sa = a->Address.lpSockaddr;
            if ((is_v4 && sa->sa_family == AF_INET &&
                    !memcmp(&((struct sockaddr_in*)sa)->sin_addr, &v4, sizeof(v4))) ||
                (is_v6 && sa->sa_family == AF_INET6 &&
                    !memcmp(&((struct sockaddr_in6*)sa)->sin6_addr, &v6, sizeof(v6)))) {
                found = (int32_t)(p->IfIndex ? p->IfIndex : p->Ipv6IfIndex);
                break;
            }
        }
    }
#else
    struct ifaddrs* list = ni_snapshot();
    for (struct ifaddrs* p = list; p && !found; p = p->ifa_next) {
        struct sockaddr* sa = p->ifa_addr;
        if (!sa || !p->ifa_name) continue;
        if ((is_v4 && sa->sa_family == AF_INET &&
                !memcmp(&((struct sockaddr_in*)sa)->sin_addr, &v4, sizeof(v4))) ||
            (is_v6 && sa->sa_family == AF_INET6 &&
                !memcmp(&((struct sockaddr_in6*)sa)->sin6_addr, &v6, sizeof(v6)))) {
            unsigned idx = if_nametoindex(p->ifa_name);
            if (!scope || scope == idx) found = (int32_t)idx;
        }
    }
#endif
    ni_release_snapshot(list);
    return found;
}

int32_t __jnative_fn_java_net_NetworkInterface_boundInetAddress0__Ljava_net_InetAddress__Z(void* addr) {
    return ni_index_for_address(addr) != 0;
}

void* __jnative_fn_java_net_NetworkInterface_getByIndex0__I_Ljava_net_NetworkInterface_(int32_t index) {
    if (index <= 0) return NULL;
    if (!gv_java_net_NetworkInterface_index_0) __jnative_fn_java_net_NetworkInterface_init___V();
    void* indices = gv_java_net_NetworkInterface_index_0;
    if (!indices || !gv_java_net_NetworkInterface_name_0 || !gv_java_net_NetworkInterface_displayName_0) return NULL;
    int32_t* ids = (int32_t*)jnative_array_data(indices);
    for (int32_t i = 0; i < jnative_array_length(indices); ++i) {
        if (ids[i] != index) continue;
        void* list = ni_snapshot();
        void* result = allocate_network_interface(jn_arr_get(gv_java_net_NetworkInterface_name_0, i),
                jn_arr_get(gv_java_net_NetworkInterface_displayName_0, i), index, list);
        ni_release_snapshot(list);
        return result;
    }
    return NULL;
}

void* __jnative_fn_java_net_NetworkInterface_getByInetAddress0__Ljava_net_InetAddress__Ljava_net_NetworkInterface_(void* addr) {
    return __jnative_fn_java_net_NetworkInterface_getByIndex0__I_Ljava_net_NetworkInterface_(ni_index_for_address(addr));
}
