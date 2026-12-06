package org.ppsspp.ppsspp;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.util.Log;

// A foreground service that keeps PPSSPP running, with network access, while the user is in another
// app for something PPSSPP is waiting on: the Google sign-in, which comes back to a server PPSSPP
// runs on 127.0.0.1. Without it, Android may block the network of a background app (the token
// request then fails) or kill it outright (the browser then gets "connection refused").
public class BackgroundTaskService extends Service {
	private static final String TAG = "PPSSPPBgTask";
	private static final String CHANNEL_ID = "background_task";
	private static final int NOTIFICATION_ID = 0x5050;
	// The native side stops us when it's done, but a stop can't arrive while the activity is gone.
	private static final long MAX_RUN_MS = 6 * 60 * 1000;

	private final Handler handler = new Handler(Looper.getMainLooper());
	private final Runnable stopper = this::stopSelf;

	static void setRunning(Context context, boolean run, String text) {
		Intent intent = new Intent(context, BackgroundTaskService.class);
		try {
			if (!run) {
				context.stopService(intent);
				return;
			}
			intent.putExtra("text", text);
			if (Build.VERSION.SDK_INT >= 26) {
				context.startForegroundService(intent);
			} else {
				context.startService(intent);
			}
		} catch (Exception e) {
			// Starting a foreground service from the background is refused on Android 12+, for one.
			Log.e(TAG, "Couldn't " + (run ? "start" : "stop") + " the service: " + e);
		}
	}

	@Override
	public int onStartCommand(Intent intent, int flags, int startId) {
		String text = intent != null ? intent.getStringExtra("text") : null;
		if (text == null || text.isEmpty()) {
			text = "PPSSPP";
		}
		Notification.Builder builder;
		if (Build.VERSION.SDK_INT >= 26) {
			NotificationManager manager = (NotificationManager)getSystemService(Context.NOTIFICATION_SERVICE);
			if (manager != null && manager.getNotificationChannel(CHANNEL_ID) == null) {
				manager.createNotificationChannel(new NotificationChannel(CHANNEL_ID, "PPSSPP", NotificationManager.IMPORTANCE_LOW));
			}
			builder = new Notification.Builder(this, CHANNEL_ID);
		} else {
			builder = new Notification.Builder(this);
		}
		Notification notification = builder
			.setSmallIcon(android.R.drawable.ic_popup_sync)
			.setContentTitle("PPSSPP")
			.setContentText(text)
			.setOngoing(true)
			.build();
		try {
			if (Build.VERSION.SDK_INT >= 29) {
				startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
			} else {
				startForeground(NOTIFICATION_ID, notification);
			}
		} catch (Exception e) {
			Log.e(TAG, "startForeground failed: " + e);
			stopSelf();
			return START_NOT_STICKY;
		}
		handler.removeCallbacks(stopper);
		handler.postDelayed(stopper, MAX_RUN_MS);
		return START_NOT_STICKY;
	}

	@Override
	public void onDestroy() {
		handler.removeCallbacks(stopper);
		super.onDestroy();
	}

	@Override
	public IBinder onBind(Intent intent) {
		return null;
	}
}
