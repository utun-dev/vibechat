package com.utun.audioprobe;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.AudioRecordingConfiguration;
import android.media.MediaRecorder;
import android.media.audiofx.AcousticEchoCanceler;
import android.media.audiofx.AudioEffect;
import android.media.audiofx.NoiseSuppressor;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import android.view.WindowManager;
import android.widget.TextView;

/** Запуск через adb. Используем текущую громкость, PCM остаётся в памяти до конца замера. */
public final class AcousticActivity extends Activity {
    private static final String TAG = "AudioProbe";
    static { System.loadLibrary("call_audio_probe"); }
    private volatile boolean cancelled;
    private volatile boolean released;
    private AcousticEchoCanceler platformAec;
    private NoiseSuppressor platformNs;

    private native boolean measure(int speaker, int mic, int seconds, int buffer, int quantum,
                                   boolean sharedOut, boolean exclusiveIn, boolean callbackIn, int usage, int target, boolean spin,
                                   boolean legacyOut, int channel, int preset, boolean nativeRate, int bursts, int effect);

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        setShowWhenLocked(true);
        setTurnScreenOn(true);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        TextView status = new TextView(this);
        status.setTextSize(18);
        status.setPadding(30, 120, 30, 30);
        setContentView(status);
        status.setText("uTun acoustic test\nBuilt-in speaker → microphone\nStop with Back");
        new Thread(this::runTest, "probe-reader").start();
    }

    @Override protected void onStop() { cancelled = true; super.onStop(); }

    private static int device(AudioManager audio, int flags, int type) {
        for (AudioDeviceInfo d : audio.getDevices(flags)) if (d.getType() == type) return d.getId();
        throw new IllegalStateException("Built-in audio device missing type=" + type);
    }

    // JNI вызывает до старта PCM. Сессия нужна только для контрольных прогонов с явным переключением AEC.
    private void configureAec(int session, boolean enable) {
        if (session <= 0 || !AcousticEchoCanceler.isAvailable())
            throw new IllegalStateException("Platform AEC unavailable session=" + session);
        platformAec = AcousticEchoCanceler.create(session);
        if (platformAec == null || !platformAec.hasControl())
            throw new IllegalStateException("Cannot control platform AEC session=" + session);
        boolean initial = platformAec.getEnabled();
        int rc = platformAec.setEnabled(enable);
        boolean actual = platformAec.getEnabled();
        Log.i(TAG, "acoustic platformAEC session=" + session + " initial=" + initial + " requested=" + enable +
            " actual=" + actual + " result=" + rc + " name=" + platformAec.getDescriptor().name);
        if (rc != AudioEffect.SUCCESS || actual != enable) throw new IllegalStateException("Platform AEC switch failed");
        if (getIntent().getBooleanExtra("noNs", false)) {
            platformNs = NoiseSuppressor.create(session);
            if (platformNs == null || !platformNs.hasControl()) throw new IllegalStateException("Cannot control platform NS");
            int nsResult = platformNs.setEnabled(false);
            boolean nsEnabled = platformNs.getEnabled();
            Log.i(TAG, "acoustic platformNS result=" + nsResult + " enabled=" + nsEnabled);
            if (nsResult != AudioEffect.SUCCESS || nsEnabled) throw new IllegalStateException("Platform NS switch failed");
        }
    }

    // У MMAP обычно нет выделенной сессии. Выводим только совпадения по устройству и источнику.
    private void logCapture(AudioManager audio, int mic, int preset) {
        if (android.os.Build.VERSION.SDK_INT < 29) {
            Log.w(TAG, "acoustic capture effects unavailable on API < 29");
            return;
        }
        try {
            int matches = 0;
            for (AudioRecordingConfiguration c : audio.getActiveRecordingConfigurations()) {
                AudioDeviceInfo device = c.getAudioDevice();
                if (device == null || device.getId() != mic || c.getClientAudioSource() != preset) continue;
                ++matches;
                Log.i(TAG, "acoustic capture id=" + mic + " client=" + preset + " source=" + c.getAudioSource() +
                    " rate=" + c.getFormat().getSampleRate() + " effects=" + c.getEffects().size() +
                    " clientEffects=" + c.getClientEffects().size() + " silenced=" + c.isClientSilenced());
                for (AudioEffect.Descriptor effect : c.getEffects())
                    Log.i(TAG, "acoustic inputEffect type=" + effect.type + " name=" + effect.name);
                for (AudioEffect.Descriptor effect : c.getClientEffects())
                    Log.i(TAG, "acoustic clientEffect type=" + effect.type + " name=" + effect.name);
                boolean aecActive = c.getEffects().stream().anyMatch(e -> AudioEffect.EFFECT_TYPE_AEC.equals(e.type)) ||
                    c.getClientEffects().stream().anyMatch(e -> AudioEffect.EFFECT_TYPE_AEC.equals(e.type));
                if (c.isClientSilenced() || (aecActive && preset != MediaRecorder.AudioSource.VOICE_COMMUNICATION)) {
                    Log.e(TAG, "acoustic capture invalid silenced=" + c.isClientSilenced() + " unexpectedAEC=" + aecActive);
                    cancelled = true;
                }
            }
            if (matches != 1) Log.w(TAG, "acoustic capture effects uncertain matches=" + matches + " mic=" + mic + " preset=" + preset);
        } catch (RuntimeException e) {
            Log.w(TAG, "acoustic cannot inspect capture effects", e);
        }
    }

    private void runTest() {
        boolean ok = false;
        AudioManager audio = getSystemService(AudioManager.class);
        boolean comm = false;
        boolean ringtone = false;
        boolean ringTrack = false;
        boolean release = getIntent().getBooleanExtra("releaseRingtone", false);
        Handler timer = new Handler(Looper.getMainLooper());
        try {
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED)
                throw new IllegalStateException("RECORD_AUDIO required, install with adb install -g");
            if (audio.getMode() != AudioManager.MODE_NORMAL || audio.isMicrophoneMute())
                throw new IllegalStateException("Audio mode=" + audio.getMode() + " microphone muted=" + audio.isMicrophoneMute());
            boolean receiver = getIntent().getBooleanExtra("receiver", false);
            int type = receiver ? AudioDeviceInfo.TYPE_BUILTIN_EARPIECE : AudioDeviceInfo.TYPE_BUILTIN_SPEAKER;
            int speaker = device(audio, AudioManager.GET_DEVICES_OUTPUTS, type);
            int mic = device(audio, AudioManager.GET_DEVICES_INPUTS, AudioDeviceInfo.TYPE_BUILTIN_MIC);
            if (getIntent().getBooleanExtra("back", false)) {
                int first = mic;
                for (AudioDeviceInfo d : audio.getDevices(AudioManager.GET_DEVICES_INPUTS))
                    if (d.getType() == AudioDeviceInfo.TYPE_BUILTIN_MIC && d.getId() != first) mic = d.getId();
                if (mic == first) throw new IllegalStateException("Second built-in mic missing");
            }
            boolean communication = getIntent().getBooleanExtra("communication", receiver);
            boolean ringMode = getIntent().getBooleanExtra("ringtone", false);
            if (release && !ringMode) throw new IllegalArgumentException("releaseRingtone requires ringtone");
            if (ringMode && (communication || receiver))
                throw new IllegalArgumentException("Ringtone mode requires speaker without communication mode");
            int defaultUsage = receiver ? AudioAttributes.USAGE_VOICE_COMMUNICATION : AudioAttributes.USAGE_GAME;
            int usage = getIntent().getIntExtra("usage", ringMode ? AudioAttributes.USAGE_NOTIFICATION_RINGTONE : defaultUsage);
            int stream = usage == AudioAttributes.USAGE_VOICE_COMMUNICATION ? AudioManager.STREAM_VOICE_CALL : AudioManager.STREAM_MUSIC;
            if (usage == AudioAttributes.USAGE_NOTIFICATION_RINGTONE) stream = AudioManager.STREAM_RING;
            String raw = audio.getProperty(AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED);
            boolean voicePerformance = getIntent().getBooleanExtra("voicePerformance", false);
            if (voicePerformance && android.os.Build.VERSION.SDK_INT < 29) throw new IllegalStateException("VOICE_PERFORMANCE requires API 29+");
            String aec = getIntent().getStringExtra("aec");
            if (aec == null) aec = "app";
            boolean voice = !aec.equals("app");
            int effect = switch (aec) {
                case "app", "voice" -> -1;
                case "off" -> 0;
                case "on" -> 1;
                default -> throw new IllegalArgumentException("Invalid AEC option " + aec);
            };
            if (voice && voicePerformance) throw new IllegalArgumentException("VOICE_PERFORMANCE requires app AEC");
            if (effect < 0 && getIntent().getBooleanExtra("noNs", false)) throw new IllegalArgumentException("noNs requires aec off or on");
            int preset = voice ? MediaRecorder.AudioSource.VOICE_COMMUNICATION :
                voicePerformance ? MediaRecorder.AudioSource.VOICE_PERFORMANCE :
                Boolean.parseBoolean(raw) ? MediaRecorder.AudioSource.UNPROCESSED : MediaRecorder.AudioSource.VOICE_RECOGNITION;
            if (preset == MediaRecorder.AudioSource.VOICE_RECOGNITION)
                Log.w(TAG, "acoustic UNPROCESSED unavailable, testing VOICE_RECOGNITION");
            if (ringMode) {
                ringtone = true;
                audio.setMode(AudioManager.MODE_RINGTONE);
                SystemClock.sleep(400);
                Log.i(TAG, "ringtone mode=" + audio.getMode() + " usage=" + usage);
                if (audio.getMode() != AudioManager.MODE_RINGTONE) throw new IllegalStateException("Ringtone mode unavailable");
                // Смена режима во время прогрева. Убираем вызов Binder из потока, который обслуживает PCM.
                if (release) timer.postDelayed(() -> {
                    try {
                        audio.setMode(AudioManager.MODE_NORMAL);
                        released = true;
                        Log.i(TAG, "ringtone released during warmup");
                    } catch (RuntimeException e) {
                        Log.e(TAG, "Early ringtone release failed", e);
                    }
                }, 800);
            } else if (communication) {
                if (android.os.Build.VERSION.SDK_INT < 31) throw new IllegalStateException("Need API 31+ for communication");
                comm = true;
                audio.setMode(AudioManager.MODE_IN_COMMUNICATION);
                AudioDeviceInfo wanted = null;
                for (AudioDeviceInfo d : audio.getAvailableCommunicationDevices()) if (d.getId() == speaker) wanted = d;
                if (wanted == null || !audio.setCommunicationDevice(wanted)) throw new IllegalStateException("Communication route unavailable");
                SystemClock.sleep(400);
                AudioDeviceInfo selected = audio.getCommunicationDevice();
                Log.i(TAG, "communication mode=" + audio.getMode() + " selected=" + selected);
                if (audio.getMode() != AudioManager.MODE_IN_COMMUNICATION || selected == null || selected.getId() != speaker)
                    throw new IllegalStateException("Communication route mismatch");
            }
            // У громкой связи и разговорного динамика разные уровни даже на одной шкале STREAM_VOICE_CALL.
            int volume = audio.getStreamVolume(stream);
            Log.i(TAG, "acoustic speaker=" + speaker + " mic=" + mic + " unprocessed=" + raw + " stream=" + stream +
                " volume=" + volume + "/" + audio.getStreamMaxVolume(stream) + " mode=" + audio.getMode() + " preset=" + preset +
                " aec=" + aec + " platformAvailable=" + AcousticEchoCanceler.isAvailable());
            if (volume == 0 || audio.isStreamMute(stream)) throw new IllegalStateException("Need audible volume on selected route");
            // Проверка параметра PAL только на стендовом OnePlus. Результат виден в журнале PAL по номеру сцены.
            if (getIntent().getBooleanExtra("ringTrack", false)) {
                if (!"CPH2749".equals(android.os.Build.MODEL) || receiver || ringMode)
                    throw new IllegalArgumentException("RingTrack test requires CPH2749 speaker without ringtone mode");
                String previous = audio.getParameters("RingTrack");
                if (!"".equals(previous) && !"RingTrack=0".equals(previous))
                    throw new IllegalStateException("Unexpected initial RingTrack value " + previous);
                ringTrack = true;
                audio.setParameters("RingTrack=1");
                Log.i(TAG, "Requested RingTrack=1 mode=" + audio.getMode() + " readback=" + audio.getParameters("RingTrack"));
            }
            if (cancelled) return;
            int selectedMic = mic;
            timer.postDelayed(() -> logCapture(audio, selectedMic, preset), 1500);
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
            ok = measure(speaker, mic, getIntent().getIntExtra("seconds", 8), getIntent().getIntExtra("buffer", 0),
                getIntent().getIntExtra("quantum", 0), getIntent().getBooleanExtra("sharedOut", false),
                getIntent().getBooleanExtra("exclusiveIn", false), getIntent().getBooleanExtra("callbackIn", false),
                usage, getIntent().getIntExtra("target", 0), getIntent().getBooleanExtra("spin", false),
                getIntent().getBooleanExtra("legacyOut", false), getIntent().getIntExtra("channel", 0), preset,
                getIntent().getBooleanExtra("nativeRate", false), getIntent().getIntExtra("bursts", 0), effect);
        } catch (RuntimeException e) {
            Log.e(TAG, "acoustic failed", e);
        } finally {
            timer.removeCallbacksAndMessages(null);
            if (platformNs != null) {
                try {
                    platformNs.release();
                } catch (RuntimeException e) {
                    Log.e(TAG, "Could not release platform NS", e);
                    ok = false;
                }
            }
            if (platformAec != null) {
                try {
                    platformAec.release();
                } catch (RuntimeException e) {
                    Log.e(TAG, "Could not release platform AEC", e);
                    ok = false;
                }
            }
            if (ringTrack) {
                try {
                    audio.setParameters("RingTrack=0");
                    Log.i(TAG, "Requested RingTrack=0 readback=" + audio.getParameters("RingTrack"));
                } catch (RuntimeException e) {
                    Log.e(TAG, "Could not release RingTrack", e);
                    ok = false;
                }
            }
            if (release && !released) {
                Log.e(TAG, "Ringtone was not released during measurement");
                ok = false;
            }
            if (comm) {
                try {
                    audio.clearCommunicationDevice();
                } catch (RuntimeException e) {
                    Log.e(TAG, "Could not release communication route", e);
                    ok = false;
                }
            }
            if (comm || ringtone) {
                try {
                    audio.setMode(AudioManager.MODE_NORMAL);
                } catch (RuntimeException e) {
                    Log.e(TAG, "Could not release audio mode", e);
                    ok = false;
                }
            }
            Log.i(TAG, "acoustic finished ok=" + ok + " cancelled=" + cancelled);
            runOnUiThread(this::finish);
        }
    }
}
