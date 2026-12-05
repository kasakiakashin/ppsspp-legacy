package org.ppsspp.ppsspp;

import android.content.Context;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.util.Log;

// Holds the locks that keep ad hoc play over the P2P tunnel (Core/HLE/P2PTunnel.cpp) responsive: a Wi-Fi
// lock, so the radio doesn't go into power save and delay or drop the UDP packets, and a multicast lock,
// so broadcast and multicast packets aren't filtered out. Native code asks for them through the
// "network_low_latency_lock" command while the tunnel is up.
//
// They're held on the application context, so an activity being recreated doesn't drop them.
class NetworkLockHelper {
	private static final String TAG = "PPSSPPNetworkLock";
	private static WifiManager.WifiLock wifiLock;
	private static WifiManager.MulticastLock multicastLock;

	static synchronized void setHeld(Context context, boolean hold) {
		if (hold) {
			acquire(context.getApplicationContext());
		} else {
			release();
		}
	}

	@SuppressWarnings("deprecation")
	private static void acquire(Context context) {
		WifiManager wifi = (WifiManager) context.getSystemService(Context.WIFI_SERVICE);
		if (wifi == null) {
			return;
		}
		try {
			if (wifiLock == null) {
				int mode = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY : WifiManager.WIFI_MODE_FULL_HIGH_PERF;
				wifiLock = wifi.createWifiLock(mode, "PPSSPP:P2PTunnel");
				wifiLock.setReferenceCounted(false);
			}
			if (!wifiLock.isHeld()) {
				wifiLock.acquire();
			}
			if (multicastLock == null) {
				multicastLock = wifi.createMulticastLock("PPSSPP:P2PTunnel");
				multicastLock.setReferenceCounted(false);
			}
			if (!multicastLock.isHeld()) {
				multicastLock.acquire();
			}
			Log.i(TAG, "Network locks acquired");
		} catch (Exception e) {
			// A missing permission (custom builds) shouldn't take the app down.
			Log.e(TAG, "Couldn't acquire the network locks: " + e);
		}
	}

	private static void release() {
		try {
			if (wifiLock != null && wifiLock.isHeld()) {
				wifiLock.release();
			}
			if (multicastLock != null && multicastLock.isHeld()) {
				multicastLock.release();
			}
			Log.i(TAG, "Network locks released");
		} catch (Exception e) {
			Log.e(TAG, "Couldn't release the network locks: " + e);
		}
	}
}
