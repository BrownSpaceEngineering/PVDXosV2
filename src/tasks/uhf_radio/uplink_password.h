#ifndef UPLINK_PASSWORD_H
#define UPLINK_PASSWORD_H

// The 4-byte password the ground sends in the SPP secondary header of every uplinked packet (see spp.h), in this order.
//
// The real one is in uplink_password_secret.h, which is gitignored: to set it, create that file next to this one with
//   #define UPLINK_PASSWORD {0x.., 0x.., 0x.., 0x..}
// Without that file, the default below (which is public) is used. Run `make clean` after creating or deleting the file.

#if __has_include("uplink_password_secret.h")
    #include "uplink_password_secret.h"
#else
    #pragma message("uplink_password_secret.h not found: using the default uplink password")
    #define UPLINK_PASSWORD {0x12, 0x34, 0x56, 0x78}
#endif

#endif // UPLINK_PASSWORD_H
