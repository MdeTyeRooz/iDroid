// SPDX-License-Identifier: GPL-3.0-or-later

// The display link: the panel's pictures as the buffers the GPU drew them into, handed to the
// program that shows them with no copy. The GPU's host process draws each presented frame into
// an AHardwareBuffer (a Vulkan swapchain image) and sends the buffer's handle; the Android app
// gives it to SurfaceFlinger as its panel layer's buffer and says when it is off the screen, so
// the swapchain takes it back.
//
// A SOCK_SEQPACKET unix socket the app listens on, in the abstract namespace (IDROID_DISPLAY_LINK_NAME):
// one message a packet, 32-bit little-endian words. An app and a host of different users (a
// host run from adb's shell) cannot connect to each other; then a relay of the app's user
// carries the packets and their file descriptors between them (tools/display-relay.c).
//
// Host to app:
//   a buffer:  'IDBF', id low, id high, width, height. The next packet is the buffer's handle,
//              as AHardwareBuffer_sendHandleToUnixSocket writes it. Sent once a buffer, before
//              its first frame.
//   a frame:   'IDFR', id low, id high, sequence, flags. Bit 0 says the packet carries an
//              acquire fence. Bit 1 says this host accepts release fences and retains frames
//              until they are released even if the app's layer goes away. Bit 2 asks when the
//              frame is on the glass ('IDPT'), of an app that says it tells.
//              Buffer id 0 (no buffer has it), sequence 0, flags 0: the GPU's layer hides, so
//              the panel link's pictures under it show, until the next frame. The frame on the
//              layer stays there and is released as before. (An app before this finds no
//              buffer 0 and answers a release of sequence 0, which no frame has.)
//   its time:  'IDTM', sequence, time low, time high, 0. Ahead of the frame of that sequence,
//              to an app that says it keeps frames to their times: the screen is not to show
//              the frame before its refresh at that time (CLOCK_MONOTONIC nanoseconds), which
//              is the refresh the guest's compositor drew it for, or one a whole number of
//              refreshes after it (kernel/frame_pace.h). A frame ready early then waits for
//              its refresh, where it would else be shown a refresh early in place of the frame
//              before it. A frame with no time ahead of it is shown as soon as it can be.
// App to host:
//   released:  'IDRL', sequence, flags. Bit 0 says exactly one release fence is attached.
//              With flags 0 the frame is already safe to reuse. A mismatched packet never
//              releases the frame.
//   showing:   'IDSH', 1 or 0, supports release fences (1 or 0). Sent at connection and at
//              each surface change. The next word is the protocol version. Version 1 apps
//              mark attached release fences and acknowledge only after release. A host that
//              requires version 1 uses the copied panel link with older apps. The last word
//              is what else the app does: bit 0, it tells when frames are on the glass; bit 1,
//              it keeps frames to their times ('IDTM').
//   on glass:  'IDPT', sequence, time low, time high, lead. Answers a frame that asked (its
//              bit 2) once the screen's compositor has shown it: when the panel lit it
//              (CLOCK_MONOTONIC nanoseconds, the present fence's time; 0 where the screen
//              gives none) and how many nanoseconds before that the compositor took the
//              frame (its latch; 0 where not known). The guest's display reports the swap to
//              iOS by it (kernel/iokit.cpp, the display's frame info). A frame the compositor
//              never took (a later one replaced it first) gets no answer.
//
// Plain C, so the app's native side, the relay and the host all include it.
#pragma once
#include <stdint.h>

#define IDROID_DISPLAY_LINK_NAME "idroid-display"

enum {
  kDisplayBuffer = 0x46424449,    // 'IDBF'
  kDisplayFrame = 0x52464449,     // 'IDFR'
  kDisplayReleased = 0x4c524449,  // 'IDRL'
  kDisplayShowing = 0x48534449,   // 'IDSH'
  kDisplayOnGlass = 0x54504449,   // 'IDPT'
  kDisplayFrameTime = 0x4d544449,  // 'IDTM'
};

enum {
  kDisplayAcquireFence = 1u << 0,
  kDisplayReleaseFences = 1u << 1,
  kDisplayGlassTime = 1u << 2,
  kDisplayReleaseFence = 1u << 0,
  kDisplayTellsGlassTimes = 1u << 0,  // of 'IDSH''s last word
  kDisplayPacesFrames = 1u << 1,      // of 'IDSH''s last word
};

enum { kDisplayVersion = 1 };

struct DisplayPacket {
  uint32_t magic;
  uint32_t a, b, c, d;  // as the message's kind says, in its order
};
