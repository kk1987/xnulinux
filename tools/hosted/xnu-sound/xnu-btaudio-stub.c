// SPDX-License-Identifier: GPL-2.0-only
// xnu-btaudio-stub: holds com.apple.BTAudioHALPlugin.xpc, so coreaudiod does not spin.
//
// The hosted system has no Bluetooth controller and mk-macvm-disk.sh disables bluetoothd, which owns that Mach
// service. The system's own BTAudioHALPlugin, which coreaudiod loads, then retries its connection in a tight loop
// (a quarter of a CPU or more, for good). This listener takes the name (org.xnulinux.btaudio-stub.plist) and accepts
// connections without answering; a connection that stays up is all the plug-in needs to stop retrying.
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>

int main(void)
{
	xpc_connection_t l = xpc_connection_create_mach_service("com.apple.BTAudioHALPlugin.xpc", NULL,
								 XPC_CONNECTION_MACH_SERVICE_LISTENER);
	xpc_connection_set_event_handler(l, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
		xpc_connection_set_event_handler(peer, ^(xpc_object_t e) { (void)e; });	/* messages: dropped */
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(l);
	dispatch_main();
}
