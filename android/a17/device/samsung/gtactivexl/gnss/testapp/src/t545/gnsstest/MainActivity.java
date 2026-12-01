// SPDX-License-Identifier: Apache-2.0
// T545 GNSS test app (not shipped). Requests GPS updates and shows satellite counts, C/N0 and fix
// accuracy only: never coordinates.
package t545.gnsstest;

import android.app.Activity;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.location.GnssStatus;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.ScrollView;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

public class MainActivity extends Activity {
    private static final String TAG = "T545GnssTest";
    private static final String[] NAMES = {"?", "GPS", "SBAS", "GLONASS", "QZSS", "BeiDou", "Galileo", "NavIC"};
    private static final int MAX_LISTED = 16;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private LocationManager mLm;
    private TextView mText;
    private long mStartMs;
    private String mEngine = "ждём запуска GNSS";
    private String mSats = "спутников пока нет";
    private String mPerConstellation = "";
    private String mList = "";
    private String mFix = "нет";

    private final Runnable mTick = new Runnable() {
        @Override
        public void run() {
            show();
            mHandler.postDelayed(this, 1000);
        }
    };

    private final LocationListener mListener = new LocationListener() {
        @Override
        public void onLocationChanged(Location l) {
            mFix = "есть, точность " + Math.round(l.getAccuracy()) + " м";
            Log.i(TAG, "fix OK, accuracy " + Math.round(l.getAccuracy()) + " m");
            show();
        }
    };

    private final GnssStatus.Callback mStatus = new GnssStatus.Callback() {
        @Override
        public void onStarted() {
            mEngine = "GNSS запущен";
            Log.i(TAG, "GNSS started");
        }

        @Override
        public void onStopped() {
            mEngine = "GNSS остановлен";
            Log.i(TAG, "GNSS stopped");
        }

        @Override
        public void onFirstFix(int ttffMillis) {
            mEngine = "первый фикс через " + ttffMillis / 1000 + " с";
            Log.i(TAG, "first fix after " + ttffMillis / 1000 + " s");
        }

        @Override
        public void onSatelliteStatusChanged(GnssStatus s) {
            int n = s.getSatelliteCount();
            int withSignal = 0, used = 0;
            float best = 0;
            int[] count = new int[NAMES.length];
            int[] countSignal = new int[NAMES.length];
            List<Integer> order = new ArrayList<>();
            for (int i = 0; i < n; i++) {
                float cn0 = s.getCn0DbHz(i);
                int c = s.getConstellationType(i);
                if (c < 0 || c >= NAMES.length) c = 0;
                count[c]++;
                if (cn0 > 0) {
                    withSignal++;
                    countSignal[c]++;
                }
                if (cn0 > best) best = cn0;
                if (s.usedInFix(i)) used++;
                order.add(i);
            }
            order.sort((a, b) -> Float.compare(s.getCn0DbHz(b), s.getCn0DbHz(a)));

            StringBuilder log = new StringBuilder();
            StringBuilder per = new StringBuilder();
            for (int c = 1; c < NAMES.length; c++) {
                if (count[c] == 0) continue;
                log.append(" c").append(c).append("=").append(count[c]);
                per.append(NAMES[c]).append(' ').append(count[c])
                        .append(" (с сигналом ").append(countSignal[c]).append(")   ");
            }
            StringBuilder list = new StringBuilder();
            for (int k = 0; k < Math.min(MAX_LISTED, order.size()); k++) {
                int i = order.get(k);
                int c = s.getConstellationType(i);
                list.append(String.format(Locale.US, "%-8s %3d  %5.1f dB-Hz  %s%n",
                        NAMES[(c < 0 || c >= NAMES.length) ? 0 : c], s.getSvid(i), s.getCn0DbHz(i),
                        s.usedInFix(i) ? "в расчёте" : ""));
            }

            mSats = n + ", с сигналом " + withSignal + ", лучший C/N0 " + Math.round(best)
                    + " dB-Hz, в расчёте " + used;
            mPerConstellation = per.toString().trim();
            mList = list.toString();
            Log.i(TAG, "sats " + n + ", with signal " + withSignal + ", best C/N0 " + Math.round(best)
                    + " dB-Hz, used in fix " + used + "," + log);
            show();
        }
    };

    private void show() {
        long sec = mStartMs == 0 ? 0 : (SystemClock.elapsedRealtime() - mStartMs) / 1000;
        mText.setText(String.format(Locale.US, "T545 GNSS test     идёт %02d:%02d%n%n", sec / 60, sec % 60)
                + "Состояние: " + mEngine + "\n"
                + "Спутники: " + mSats + "\n"
                + (mPerConstellation.isEmpty() ? "" : mPerConstellation + "\n")
                + "Фикс: " + mFix + "\n\n"
                + (mList.isEmpty() ? "" : "Самые сильные спутники:\n" + mList + "\n")
                + "На улице, под открытым небом, Wi-Fi включён. Первый фикс может занять 1-15 минут.\n"
                + "Экран не гаснет, пока приложение открыто.");
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        final int pad = Math.round(16 * getResources().getDisplayMetrics().density);
        mText = new TextView(this);
        mText.setTextSize(20);
        mText.setTypeface(Typeface.MONOSPACE);
        ScrollView root = new ScrollView(this);
        root.addView(mText);
        // targetSdk 35+ windows are edge-to-edge: keep the text clear of the status and navigation bars
        root.setOnApplyWindowInsetsListener((v, in) -> {
            Insets i = in.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(i.left + pad, i.top + pad, i.right + pad, i.bottom + pad);
            return WindowInsets.CONSUMED;
        });
        setContentView(root);
        mLm = (LocationManager) getSystemService(LOCATION_SERVICE);
        Log.i(TAG, "providers: " + mLm.getAllProviders() + ", gps enabled: "
                + mLm.isProviderEnabled(LocationManager.GPS_PROVIDER));
        show();
    }

    @Override
    protected void onResume() {
        super.onResume();
        mStartMs = SystemClock.elapsedRealtime();
        try {
            mLm.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000, 0, mListener);
            mLm.registerGnssStatusCallback(getMainExecutor(), mStatus);
        } catch (SecurityException | IllegalArgumentException e) {
            mEngine = "не удалось запросить GPS: " + e.getMessage();
            Log.e(TAG, "cannot request GPS: " + e);
        }
        mHandler.post(mTick);
    }

    @Override
    protected void onPause() {
        super.onPause();
        mHandler.removeCallbacks(mTick);
        mLm.removeUpdates(mListener);
        mLm.unregisterGnssStatusCallback(mStatus);
    }
}
