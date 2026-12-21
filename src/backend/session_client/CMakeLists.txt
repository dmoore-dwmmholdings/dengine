# src/backend/session_client: module `session_client` (target de_session_client), layer host.
# DENG-1439.
#
# The joining side of sessions, split out of de_backend so it builds on iOS, where the server side
# (module backend, DE_WITH_BACKEND) is off:
#   session_lan_client.c  LAN advert and request codecs, the browser and the join
#                         (include/dengine/de_session_lan.h; the host stays in session_lan.c)
#   session_udp_client.c  de_session_udp_client_* (include/dengine/de_session_net.h; the server
#                         stays in session_udp.c)
# It needs Monocypher (the CPace host authentication and the wipes) and, for the join and the UDP
# client, the net module (`#if DE_HAS_NET`); without it those return DE_ERR_UNSUPPORTED. The codecs
# and the browser do not need it. Like backend_client, the sources stay in src/backend/ and this
# module only lists them. It is built whenever backend_client is (DE_WITH_BACKEND_CLIENT); the
# module backend links it, so desktop builds are unchanged.
de_add_module(
    NAME session_client
    LAYER host
    SOURCES
        ../session_lan_client.c
        ../session_udp_client.c
        ../session_lan_internal.h
        ../backend_internal.h
    DEPS core platform backend_client
    OPTIONAL_DEPS net
    OPTIONAL_OPTION DE_WITH_BACKEND_CLIENT
    LIBS de_tp_monocypher
)
