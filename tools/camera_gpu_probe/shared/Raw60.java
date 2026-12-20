package org.utunlab.cameragpu;

import android.os.Build;
import android.util.Size;

/** Только проверенный HAL. В режиме 60 fps запись начинается со строки 0, хвост RAW16 не обновляется. */
public final class Raw60 {
    private Raw60() {}
    public static final int ACTIVE_ROWS = 1856;
    public static boolean supported(String camera, Size size) {
        return "CPH2749".equals(Build.MODEL) && "fdc0b2de65".equals(Build.VERSION.INCREMENTAL) &&
            "1".equals(camera) && size.getWidth() == 3280 && size.getHeight() == 2464;
    }
}
