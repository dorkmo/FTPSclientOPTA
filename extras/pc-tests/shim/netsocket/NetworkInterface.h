// SPDX-License-Identifier: CC0-1.0
// PC stand-in for Mbed's NetworkInterface: name lookup only.
#pragma once
#include "netsocket/nsapi_types.h"
#include "netsocket/SocketAddress.h"
class NetworkInterface {
public:
    virtual ~NetworkInterface() {}
    virtual nsapi_error_t gethostbyname(const char *host, SocketAddress *address,
                                        nsapi_version_t version = NSAPI_UNSPEC,
                                        const char *interface_name = NULL);
    static NetworkInterface *get_default_instance();
};
