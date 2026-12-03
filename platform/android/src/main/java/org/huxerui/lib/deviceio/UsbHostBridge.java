package org.huxerui.lib.deviceio;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.os.Build;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;

final class UsbHostBridge implements AutoCloseable {
    private static final int GRANTED = 0;
    private static final int WAITING = 1;
    private static final int REQUIRED = 2;
    private static final int DENIED = 3;
    private static final int DISCONNECTED = 4;
    private static final int UNSUPPORTED = 5;
    private static final int IO = 6;
    private static final int REMOVED = 7;
    private static final AtomicInteger nextRequestCode = new AtomicInteger();

    static final class DeviceRecord {
        final String path;
        final long attachment;
        final String name;
        final int vendorId;
        final int productId;
        final int[] acmInterfaces;

        DeviceRecord(UsbDevice device, long attachment) {
            this.path = device.getDeviceName();
            this.attachment = attachment;
            this.name = device.getProductName();
            this.vendorId = device.getVendorId();
            this.productId = device.getProductId();
            ArrayList<Integer> interfaces = new ArrayList<>();
            for (int i = 0; i < device.getInterfaceCount(); ++i) {
                UsbInterface item = device.getInterface(i);
                if (item.getInterfaceClass() == UsbConstants.USB_CLASS_COMM &&
                        item.getInterfaceSubclass() == 2 && item.getAlternateSetting() == 0 &&
                        !interfaces.contains(item.getId())) {
                    interfaces.add(item.getId());
                }
            }
            acmInterfaces = new int[interfaces.size()];
            for (int i = 0; i < acmInterfaces.length; ++i) acmInterfaces[i] = interfaces.get(i);
        }
    }

    private final Context context;
    private final UsbManager usbManager;
    private final String permissionAction;
    private final long bridge;
    private final Map<String, Long> attachments = new HashMap<>();
    private final Map<String, PendingIntent> requests = new HashMap<>();
    private long nextAttachment = 1;
    private boolean registered;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context origin, Intent intent) {
            if (permissionAction.equals(intent.getAction())) {
                String path = intent.getStringExtra("path");
                long attachment = intent.getLongExtra("attachment", 0);
                String key = key(path, attachment);
                if (requests.remove(key) == null) return;
                int current = access(path, attachment);
                notifyPlatform(bridge, path, attachment, current == REQUIRED ? DENIED : current);
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(intent.getAction())) {
                UsbDevice device = Build.VERSION.SDK_INT >= 33
                        ? intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice.class)
                        : legacyDetachedDevice(intent);
                if (device != null) remove(device.getDeviceName());
            }
        }
    };

    UsbHostBridge(Context host, long bridge) {
        context = host.getApplicationContext();
        this.bridge = bridge;
        permissionAction = context.getPackageName() + ".deviceio.USB_PERMISSION." + UUID.randomUUID();
        usbManager = context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_USB_HOST)
                ? (UsbManager) context.getSystemService(Context.USB_SERVICE) : null;
        if (usbManager != null) {
            IntentFilter filter = new IntentFilter(permissionAction);
            filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
            if (Build.VERSION.SDK_INT >= 33) {
                context.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
            } else {
                context.registerReceiver(receiver, filter);
            }
            registered = true;
        }
    }

    @SuppressWarnings("deprecation")
    private static UsbDevice legacyDetachedDevice(Intent intent) {
        return intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
    }

    private static String key(String path, long attachment) {
        return path + "/" + attachment;
    }

    private void remove(String path) {
        Long attachment = attachments.remove(path);
        if (attachment == null) return;
        PendingIntent request = requests.remove(key(path, attachment));
        if (request != null) request.cancel();
        notifyPlatform(bridge, path, attachment, REMOVED);
    }

    DeviceRecord[] enumerate() {
        if (usbManager == null) return null;
        Map<String, UsbDevice> devices = usbManager.getDeviceList();
        for (String path : new ArrayList<>(attachments.keySet())) {
            if (!devices.containsKey(path)) remove(path);
        }
        ArrayList<DeviceRecord> result = new ArrayList<>();
        for (UsbDevice device : devices.values()) {
            String path = device.getDeviceName();
            Long attachment = attachments.get(path);
            if (attachment == null) {
                attachment = nextAttachment++;
                attachments.put(path, attachment);
            }
            result.add(new DeviceRecord(device, attachment));
        }
        return result.toArray(new DeviceRecord[0]);
    }

    private UsbDevice current(String path, long attachment) {
        Long generation = attachments.get(path);
        return generation != null && generation == attachment ? usbManager.getDeviceList().get(path) : null;
    }

    int access(String path, long attachment) {
        if (usbManager == null) return UNSUPPORTED;
        UsbDevice device = current(path, attachment);
        if (device == null) return DISCONNECTED;
        try {
            return usbManager.hasPermission(device) ? GRANTED : REQUIRED;
        } catch (SecurityException failure) {
            return DENIED;
        }
    }

    int requestAccess(String path, long attachment) {
        int status = access(path, attachment);
        if (status != REQUIRED) return status;
        String key = key(path, attachment);
        if (requests.containsKey(key)) return WAITING;
        UsbDevice device = current(path, attachment);
        if (device == null) return DISCONNECTED;
        // The broadcast identifies this request. Query the grant from UsbManager rather than from fill-in extras.
        Intent result = new Intent(permissionAction).setPackage(context.getPackageName())
                .putExtra("path", path)
                .putExtra("attachment", attachment);
        PendingIntent request = PendingIntent.getBroadcast(context, nextRequestCode.getAndIncrement(), result,
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_ONE_SHOT);
        requests.put(key, request);
        try {
            usbManager.requestPermission(device, request);
            return WAITING;
        } catch (RuntimeException failure) {
            requests.remove(key);
            request.cancel();
            return failure instanceof SecurityException ? DENIED : IO;
        }
    }

    UsbDeviceConnection open(String path, long attachment) {
        UsbDevice device = current(path, attachment);
        return device == null ? null : usbManager.openDevice(device);
    }

    @Override public void close() {
        if (registered) context.unregisterReceiver(receiver);
        registered = false;
        for (PendingIntent request : requests.values()) request.cancel();
        requests.clear();
        attachments.clear();
    }

    private static native void notifyPlatform(long bridge, String path, long attachment, int status);
}
