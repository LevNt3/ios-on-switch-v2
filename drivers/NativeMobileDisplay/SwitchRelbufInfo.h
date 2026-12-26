// SPDX-License-Identifier: BSD-2-Clause-Patent
// 24B119's release-buffer notification (IOMobileFramebuffer notification type 7). IOMobileGraphicsFamily owns all of
// it: the user client's own registerNotificationPort keeps the type 7 port, EnableNotifications (selector 72) queues
// the client on the framebuffer's type 7 list, the client's stop takes it off, and the family's sender
// (native_legacy_relbuf_notify) sends {swap id, time1, time2} to every client on that list. A J181's display pipe calls
// the sender from its event a millisecond before each frame boundary, for the swap about to latch, with that boundary
// as both times. Nothing here registers, filters or keeps clients.
//
// The pipe skips a swap whose request word at +0x3ec is set: IOMobileFramebufferSetIdleBuffer sets it (8) on an
// idle-buffer swap. That word is the third of validateSwap's swapOptions words, which must all be 0, so an idle-buffer
// swap is never accepted here, never retired at a latch, and never sent for: the same as the pipe.
//
// QuartzCore's side (24B119): with SupportRelbufInfoCb published, Core Animation's display timer fires 500 us before
// its vsync time T. IOMFBDisplay::wait_for_relbuf_info(T) then returns at once when the newest notification it has
// heard has a time1 plus 750 us past T; otherwise it makes one timed wait, which the next notification ends whatever
// its time, and T ends at the latest. A notification it does not hear in time therefore costs what no notification
// costs: the frame starts at T, as on a J181. The times are mach_absolute_time: relbuf_info_callback subtracts the
// sleep offset only on an always-on device (CADeviceSupportsAndromeda), which a J181 is not.
#pragma once
#include <stdint.h>

namespace switch_relbuf_info {

constexpr uint64_t kFreshUs = 750;

// The time sent for a swap seen latched at frame end shownAt: the Presentation_time this driver reports for it, the
// frame end plus the presentation lead. The lead (650 us) was fitted from device logs, not read from QuartzCore; a
// recorder capture puts Core Animation's T at about the same point. Should T land more than 750 us after this time, the
// notification is stale when the render thread looks and it waits as it would without one.
inline uint64_t releasedAt(uint64_t shownAt, uint64_t presentationLead)
{
    return shownAt + presentationLead;
}

}  // namespace switch_relbuf_info
