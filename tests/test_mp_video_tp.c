/* Link with XQUIC or its transport parameter, CID and varint objects. */
#include "src/transport/xqc_transport_params.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

int main(void)
{
    uint8_t wire[1024];
    xqc_transport_params_t a = {0}, b = {0};
    size_t n = 0, before = 0;
    xqc_init_transport_params(&a);
    a.enable_multipath = 1;
    a.multipath_version = XQC_MULTIPATH_10;
    a.init_max_path_id = 4;
    assert(!xqc_encode_transport_params(&a, XQC_TP_TYPE_CLIENT_HELLO, wire, sizeof(wire), &before));
    assert(!xqc_decode_transport_params(&b, XQC_TP_TYPE_CLIENT_HELLO, wire, before));
    assert(!b.accept_mp_time && b.enable_multipath);
    a.accept_mp_time = 1;
    assert(!xqc_encode_transport_params(&a, XQC_TP_TYPE_CLIENT_HELLO, wire, sizeof(wire), &n));
    assert(n == before + 6);
    assert(!xqc_decode_transport_params(&b, XQC_TP_TYPE_CLIENT_HELLO, wire, n));
    assert(b.accept_mp_time && b.enable_multipath);
    assert(xqc_encode_transport_params(&a, XQC_TP_TYPE_CLIENT_HELLO, wire, n-1, &n) < 0);
    puts("MP feedback transport parameter OK");
    return 0;
}
