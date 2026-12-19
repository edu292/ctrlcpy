import java.io.InputStream;
import java.lang.reflect.Method;

import android.os.Binder;
import android.os.CombinedVibration;
import android.os.IBinder;
import android.os.VibrationAttributes;
import android.os.VibrationEffect;

public class Rumble {
    public static void main(String[] args) throws Exception {
        Class<?> smClass = Class.forName("android.os.ServiceManager");
        IBinder binder = (IBinder) smClass.getMethod("getService", String.class)
                .invoke(null, "vibrator_manager");
        if (binder == null) {
            System.err.println("vibrator_manager service not found");
            System.exit(1);
        }

        Class<?> stubClass = Class.forName("android.os.IVibratorManagerService$Stub");
        Object vmService = stubClass.getMethod("asInterface", IBinder.class)
                .invoke(null, binder);

        Method vibrateMethod = vmService.getClass().getMethod(
                "vibrate",
                int.class, int.class, String.class, CombinedVibration.class,
                VibrationAttributes.class, String.class, IBinder.class);
        Method cancelMethod = vmService.getClass().getMethod(
                "cancelVibrate",
                int.class, IBinder.class);

        int uid = android.os.Process.myUid();
        int deviceId = 0;
        String opPkg = "com.android.shell";
        String reason = "haptics";
        IBinder token = new Binder();
        VibrationAttributes attrs = new VibrationAttributes.Builder()
                .setUsage(VibrationAttributes.USAGE_MEDIA)
                .build();

        InputStream in = System.in;
        int amp;
        while ((amp = in.read()) != -1) {
            if (amp == 0) {
                cancelMethod.invoke(vmService, -1, token);
            } else {
                CombinedVibration effect = CombinedVibration.createParallel(
                        VibrationEffect.createOneShot(60000L, amp));
                vibrateMethod.invoke(vmService, uid, deviceId, opPkg, effect, attrs, reason, token);
            }
        }

        cancelMethod.invoke(vmService, -1, token);
    }
}
