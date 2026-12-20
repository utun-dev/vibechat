# Задержка камеры, аппаратного AVC и вывода на экран

Замеры на Galaxy A52, проверенные настройки и причины неудачных попыток собраны в [журнале экспериментов](RESULTS.txt).

Отдельный Android APK снимает отражение верхней части экрана в зеркале. Он сохраняет время реального показа метки, сенсорные метки Camera2, готовность AVC и показ кадра превью или декодера. Анализатор на компьютере находит первое устойчивое пересечение 50% контраста по декодированному видео. Первые 16 переключений определяют область отражения. Отсчёт начинается в момент показа исходной метки по данным дисплея. Физическое время отклика пикселя панели требует отдельного оптического датчика.

## Захват и обработка

По умолчанию выход 1280×720, 30 кадров/с. Аргументы `--width` и `--height` задают выходной размер. В обычной сессии камера также формирует превью. Стенд запрашивает у аппаратного AVC Baseline 4 Мбит/с, GOP 1 с, ноль B-кадров и нулевую задержку. Исходный PTS сохраняется при обработке.

| Аргумент `route` | Данные от камеры до кодера |
|---|---|
| `direct` | Камера формирует кадр точного выходного размера в Surface аппаратного кодера. |
| `writer-upload` | NDK AImageReader получает RAW16. Загружается центральный участок Bayer. Один фрагментный шейдер совмещает восстановление цвета, resize и преобразование в BT.709 и пишет сразу в YUV420-буфер кодера. ImageWriter передаёт буфер с GPU fence. Требуется API 33+. |
| `writer` | Тот же YUV-выход. На входе стенд запрашивает GPU usage и проверяет импорт RAW AHardwareBuffer по 64 значениям, доступным также с CPU. При несовпадении использует загрузку RAW. |
| `gpu`, `upload` | Фрагментный шейдер рисует в EGL Surface кодера. Формат поверхности проверяется на устройстве. `gpu` сначала проверяет прямой импорт, `upload` использует загрузку. |
| `packed`, `packed-upload` | Один compute dispatch формирует NV12. После завершения результат копируется в доступные плоскости реального входного слота кодера. |

Стенд выбирает наименьший объявленный RAW-размер выбранной фронтальной камеры, покрывающий обе стороны вывода. При ширине в пределах 4% от двойной целевой используется центральный участок с точным отношением 2:1. У фронтального ID 3 Galaxy A52 это 2560×1440 из 2640×1980. Шейдер учитывает раскладку Bayer, чёрный и белый уровни, последние доступные для данного кадра коэффициенты баланса белого и матрицу цветокоррекции. Обработку RAW можно проверить по цветным меткам и отдельно по синтетическим данным.

## Запуск

Нужны Android SDK 36, NDK 29.0.14206865, build-tools 36.1.0, JDK, Python 3 с NumPy/SciPy и ffmpeg. Каждый прогон пишет в новый каталог. Телефон должен быть разблокирован, в отражении должны быть видны оба поля метки. Идентификаторы камер зависят от устройства.

```sh
export ANDROID_HOME="$HOME/android"
build=$(mktemp -d)
./build.sh "$build"
adb devices
serial=RZ8R72MG64B
adb -s "$serial" install -r -g "$build/probe.apk"
python3 run.py "$serial" /tmp/front-direct direct 3 32
python3 run.py "$serial" /tmp/front-yuv writer-upload 3 32
python3 optical.py /tmp/front-direct /tmp/front-yuv
python3 stats.py /tmp/front-direct /tmp/front-yuv
```

По умолчанию выдержка 4 мс, ISO 1200. С `--ae` экспозицию выбирает камера. Для сравнения оптической задержки используйте по три коротких прогона каждого варианта и объединяйте измерения отдельных переключений. Карта системных нагрузок включает CPU приложения, камеры и кодека в процентах одного ядра. Счётчик KGSL охватывает весь GPU телефона, включая метку и вывод. Доступность счётчиков зависит от прошивки и прав.

Для аппаратных меток ISP на A52 есть `--trace`. На устройстве с уже доступным root скрипт создаёт отдельный временный экземпляр tracefs с часами mono, включает только события камеры и после прогона удаляет этот экземпляр. Сам APK работает с обычным разрешением камеры. Без tracefs доступны оптические времена и идентификация кадров по PTS. После испытаний удалите `org.utunlab.cameragpu` и верните adbd в исходный режим, если включали root.

Для покадрового разбора прямого тракта A52 флаг `--trace-codec` включает также события Qualcomm VIDC.
Например, запустите `python3 run.py "$serial" /tmp/front-vidc direct 1 8 --trace-codec --no-video`, затем
`python3 stats.py /tmp/front-vidc`. В `frames.csv` появятся времена от сенсорной метки до SOF, от EOF до подачи входа
в VIDC (ETB), до готовности сжатого выхода (FTB done) и до получения этого кадра приложением. Вход и выход VIDC
сопоставляются по точному PTS в микросекундах. Сводка `summary.json` содержит квантили и число полных цепочек после прогрева.

### Проверка High Speed и ограничения частоты кодера

На A52 для 120 кадров/с работает один выход Camera2 в Surface кодера. Режим `--high-speed` совместим с `direct` без `--screen`.
Запрашиваются фиксированный диапазон [120,120] и штатная серия Camera2. Параметр `--encoder-limit` задаёт
[`KEY_MAX_FPS_TO_ENCODER`](https://developer.android.com/reference/android/media/MediaFormat#KEY_MAX_FPS_TO_ENCODER).
Кодер отбрасывает лишние входные кадры. Номинальный `KEY_FRAME_RATE` во всех опытах оставлен 30 для сравнения с базовым профилем.
Для проверки автоматической экспозиции добавьте `--ae`. Без root уберите `--trace-codec`.

```sh
python3 run.py "$serial" /tmp/base30 direct 1 24 --trace-codec
python3 run.py "$serial" /tmp/fast120 direct 1 24 --high-speed --trace-codec
python3 run.py "$serial" /tmp/fast60 direct 1 24 --high-speed --encoder-limit 60 --trace-codec
python3 run.py "$serial" /tmp/fast30 direct 1 24 --high-speed --encoder-limit 30 --trace-codec
python3 optical.py /tmp/base30 /tmp/fast120 /tmp/fast60 /tmp/fast30
python3 stats.py /tmp/base30 /tmp/fast120 /tmp/fast60 /tmp/fast30
```

Для сравнения используйте `optical_ms`, `stable_fps`, `avc_arrival_interval_ms`. В прямом тракте
[`Surface` кодера использует MONOTONIC](https://developer.android.com/reference/android/hardware/camera2/params/OutputConfiguration#TIMESTAMP_BASE_DEFAULT).
Поэтому `surface_pts_to_avc_ms` доступно и для кадров без собственных метаданных. В High Speed на A52 один результат
Camera2 приходится на четыре входных кадра. Анализатор отдельно показывает `isp_irq` и пропускает привязку SOF/EOF
к конкретному кадру серии. Для VIDC сохраняется сопоставление по PTS. На API 34+ `meta.csv` сохраняет значение
`onReadoutStarted` в `readout_ns`. Отсутствующие и некорректные метки подсчитываются отдельно и исключаются из расчёта.

### Профилирование обработки RAW

```sh
python3 run.py "$serial" /tmp/front-profile writer-upload 3 12 --verify-gpu --trace
python3 stats.py /tmp/front-profile
python3 run.py "$serial" /tmp/front-color writer-upload 3 14 --chart --ae
python3 chart.py /tmp/front-color
```

`--verify-gpu` ожидает GL fence каждого восьмого кадра только в отдельном профилирующем прогоне. Обычный тракт передаёт fence потребителю. `--scalar` отключает специализацию 2:1. `--no-timer` отключает GL timer queries. На Adreno 618 сигнал завершения подтвердил время фрагментного прохода. Compute timer на этой версии драйвера возвращал меньше 0,01 мс, поэтому анализатор сохраняет его отдельно как показание драйвера и исключает из сравнения.

## Вывод и джиттер

Верхняя метка и видео используют два независимых SurfaceView. `preview` показывает выход камеры, `decoder` показывает тот же AVC после аппаратного декодирования на телефоне. Такой loopback позволяет отдельно измерить работу камеры, кодека и дисплея без сети.

| Суффикс `--screen` | Поведение |
|---|---|
| `-immediate` | Рисует внешний OES-буфер GPU сразу после уведомления SurfaceTexture. |
| `-vsync` | Ждёт следующего Choreographer frame callback перед рисованием. |
| `-paced` | Сразу рисует кадр и задаёт EGL время показа. По feedback дисплея оценивает период обновления, по P95 времени от PTS до готовности GPU и от latch до показа выбирает ближайшее достижимое обновление. Каждые 48 показов обновляет оценку с ограничением шага. |
| `-layer` | Камера или декодер отправляет буфер прямо в SurfaceView. Скрипт отдельно опрашивает историю соответствующего слоя SurfaceFlinger и сопоставляет по временным меткам. |

```sh
python3 run.py "$serial" /tmp/preview direct 3 26 --screen preview-immediate --hz 60
python3 run.py "$serial" /tmp/viewer direct 3 26 --screen decoder-paced --hz 60
python3 screen_stats.py /tmp/preview /tmp/viewer
python3 run.py "$serial" /tmp/layer direct 3 26 --screen decoder-layer --hz 60
python3 layer_stats.py /tmp/layer
```

`--hz` задаёт пожелание окну, итоговую частоту показывает журнал. Для покадровых процентилей экрана исключаются первые 60 и последние 5 отправок. Длинным для 30 fps при панели 60 Гц считается интервал свыше 41,7 мс. Анализатор сравнивает два последовательных показа и находит этап с наибольшим увеличением задержки. Это локализует задержку до границ этапа. Для прямого слоя пропуски в истории SurfaceFlinger учитываются отдельно, при неполном покрытии оптический процентиль не вычисляется.

| Результат | Содержимое |
|---|---|
| `frames.csv`, `summary.json` | PTS, sensor→AVC, EOF→RAW/AVC при доступной трассе, нагрузка, интервалы датчика и выдачи кодера, P50/P95/P99/max. |
| `profile.csv`, `gpu.csv` | CPU-вызовы, передача RAW и слота кодера, отправка шейдера, асинхронный GPU timer и выборочная проверка fence. Этапы CPU и GPU могут перекрываться. |
| `render.csv`, `display-frames.csv`, `decode.csv` | Связь между исходным кадром, декодированием, SurfaceTexture, EGL swap, готовностью GPU, захватом композитором и реальным показом. |
| `optical.csv`, `optical-screen.csv` | От появления метки до готового AVC или до первого показа кадра с её отражением. |
| `jitter.json`, `long-intervals.csv` | Частота длинных интервалов, их идентификаторы и изменение задержки по этапам. |
| `layer.csv`, `layer-summary.json` | Системные desired/ready/present и покрытие временных меток прямого слоя. |

Синтетическая проверка NV12 для четырёх раскладок Bayer на Linux с EGL/Mesa сравнивает выход GPU с независимым CPU-расчётом.

```sh
cc -O2 host/check.c -lEGL -lGLESv2 -lm -o "$build/check"
for variant in generic exact paired; do EGL_PLATFORM=surfaceless "$build/check" "$variant"; done
```

Описание платформенных интерфейсов. [ImageWriter](https://developer.android.com/reference/android/media/ImageWriter), [GL_EXT_YUV_target](https://registry.khronos.org/OpenGL/extensions/EXT/EXT_YUV_target.txt), [EGL_ANDROID_get_frame_timestamps](https://registry.khronos.org/EGL/extensions/ANDROID/EGL_ANDROID_get_frame_timestamps.txt), [SurfaceFlinger](https://source.android.com/docs/core/graphics/surfaceflinger-windowmanager).

## Сетевой эфир Android → ChatGUI и Android

Измерительный профиль `com.utun.stripeprobe` запускает те же классы камеры, EGL, кодера, сервиса и плеера, которые использует приложение. Для оптического теста с зеркалом выше используется другой APK. В сетевом тесте начальная граница — PTS поверхности кодера, конечная — возврат успешного UDP sendto на источнике.

Сборка из корня отдельной рабочей копии с исследуемым кодом:

```bash
git apply tools/camera_gpu_probe/stream/udp-send.patch
cd tools/chatgui-android
./gradlew -I ../camera_gpu_probe/stream/fixture.gradle :app:assembleDebug :app:assembleDebugAndroidTest
adb -s "$SERIAL" install -r -g app/build/outputs/apk/debug/app-debug.apk
adb -s "$SERIAL" install -r app/build/outputs/apk/androidTest/debug/app-debug-androidTest.apk
adb -s "$SERIAL" shell am instrument -w com.utun.stripeprobe.test/com.utun.chat.StripeProbe
```

Повторить установку и запуск на втором устройстве. Для серии нагрузки собирать этот же профиль из исходников без UDP-пробы. Команды ниже выполнять из корня проекта в другом терминале. Оба тестовых профиля и ChatGUI должны состоять в общей группе с работающим ETCP-соединением. Команда `join` принимает обычное приглашение группы, `channels` показывает результат. Публичный адрес источника возвращает `ready`.

```bash
probe=tools/camera_gpu_probe/stream/command.py
python3 "$probe" "$SOURCE" ready
adb -s "$SOURCE" logcat -T 1 -v epoch 'utun-gui:V' 'camera-udp:D' '*:S' > source.log
```

В другом терминале запустить источник. Аргументы `source` — группа, ID камеры, режим задержки (0 — обычный, 1 — без полос, 4 — четыре полосы), ручная выдержка (0/1), затем необязательные битрейт в бит/с и частота камеры в кадрах/с. Для четырёх полос по умолчанию выбирается RAW на совместимой камере или GPU. Последний аргумент `gpu` соответствует снятой галочке «Использовать RAW». Тест использует аппаратный AVC 1280×720, по умолчанию 30 fps, и реальный микрофон. Взять epoch из строки `publisher opened`. После появления подписанного объявления на Q8 открыть эту эпоху на нём и в ChatGUI.

```bash
probe=tools/camera_gpu_probe/stream/command.py
python3 "$probe" "$SOURCE" source "$GROUP" 1 1 1
# Для отдельного прогона 120 → 60 вместо предыдущей команды
# python3 "$probe" "$SOURCE" source "$GROUP" 1 1 1 1500000 120
# Для проверки четырёх полос с отключённым RAW
# python3 "$probe" "$SOURCE" source "$GROUP" 1 4 0 2000000 30 gpu
python3 "$probe" "$VIEWER" view "$GROUP" "$SOURCE_ADDRESS" "$EPOCH"
python3 "$probe" "$SOURCE" hide
python3 "$probe" "$SOURCE" show
python3 "$probe" "$SOURCE" stop
python3 "$probe" "$VIEWER" stop
python3 tools/camera_gpu_probe/stream_stats.py source.log --epoch "$EPOCH" --peer "$UDP_PEER" --lo "$FIRST_PTS" --hi "$LAST_PTS"
```

Для контроля повторить с параметрами `1 0 0` после группы, для одной полосы с AE — с `1 1 0`. Использовать отдельный лог каждой эпохи. `--lo/--hi` задают относительные PTS в мкс после прогрева и до остановки, `--peer` — hex ID первого сетевого соседа из `camera-udp`. Начало кадра опознаётся по полному заголовку DATA той же эпохи и пути длины один. При повторах берётся самая ранняя совпавшая отправка. Анализатор сообщает число сопоставленных кадров.

Для CPU и интервалов экрана вызвать `quiet` на обоих устройствах до начала прогона. CPU процесса — разность utime+stime в `/proc/PID/stat`, делённая на CLK_TCK и время наблюдения. При наличии нескольких ядер сумма может превышать 100%. На Q8 выбрать слой SurfaceView из `dumpsys SurfaceFlinger --list`, опрашивать `dumpsys SurfaceFlinger --latency 'имя слоя'` раз в 0,8 с. Оставить положительные фактические present timestamp из второго столбца, исключить незавершённые fence и повторы кольца. Первый снимок задаёт начало окна. В архиве сохранены интервалы до каждого следующего показа. Команда `quit` завершает instrumentation. Рабочий APK собирается из исходников без измерительного патча и без `fixture.gradle`.

### Проверка 120 → 60

Профиль 120 fps требует Android 10 или новее и доступного режима Camera2 High Speed 1280×720 при [120,120].
Для прямых 60 fps указать в последнем аргументе 60, если камера объявляет такой режим.
Для проверки автоэкспозиции на 120 fps использовать `source "$GROUP" 1 1 0 1500000 120`.
На A52 для стабильной съёмки требовались 4 мс. Это отдельная настройка.

В `capture started` проверить `sendFps=60 outputs=1`, затем в `camera rate check` сравнить частоту по PTS и по времени доставки.
В трассе `camera pair` каждой паре соответствует один `submitted` с исходным `surfacePtsNs`. Чтобы сопоставить с `encoder to publisher`,
вычислить `surfacePtsNs // 1000 - origin // 1000` в микросекундах. Сравнить `received` и `submitted` в `camera 120→60 closed`.
В `capture video cleanup confirmed` проверить счётчики кодера, `ptsGaps` и `maxPtsIntervalUs`. Сводка сохраняется, даже когда
logcat теряет отдельные строки trace. Время передачи в издатель не включает последующую отправку UDP и воспроизведение.

## Раннее чтение RAW полосами

Экспериментальный режим для фронтальной камеры, Android 13+, 1280×720. Работает с обычным разрешением CAMERA.
Чтение во время DMA выходит за пределы штатной синхронизации Android. Включать только на стенде.
Для проверки нужны активная камера и включённый экран. Кадры и AVC на диск не сохраняются.

```sh
python3 run.py "$serial" /tmp/early stripes 1 10 --stripes 4 --no-video
python3 run.py "$serial" /tmp/check stripes 1 40 --stripes 4 --no-video --verify-gpu
python3 run.py "$serial" /tmp/negative stripes-control 1 5 --stripes 4 --no-video --verify-gpu
python3 run.py "$serial" /tmp/decoded stripes-decode 1 5 --stripes 4 --no-video
python3 run.py "$serial" /tmp/pulse stripes-decode 1 6 --stripes 4 --no-video --raw60 --pulse --no-timer
python3 stripe_stats.py /tmp/pulse
python3 stripe_stats.py /tmp/early /tmp/check /tmp/negative
```

- `--raw60` выбирает 60 fps для полос на фронтальной камере OnePlus CPH2749, сборка fdc0b2de65.
  Размер буфера RAW16 остаётся 3280×2464, обновляются верхние 1856 строк. В проверочной серии
  `--verify-gpu` сравнивает только слот 0, так как чтение всех слотов с GPU срывает частоту.
- `stripes` требует прямой импорт RAW16 через EGLImage с проверкой 64 значений.
  Процессор опрашивает три участка последней нужной строки. После обнаружения изменения выдерживается минимум 160 мкс.
  Один проход GLES на полосу совмещает Bayer, масштабирование и BT.709. ImageWriter передаёт YUV420 с fence своему MediaCodec.
  Между 1 и 4 полосами выбирает `--stripes`, по умолчанию 3. Границы округляются как у отправителя ChatGUI.
- Первое появление каждого слота нужно для регистрации. До 24 последовательных интервалов и при пропуске сигнала
  оставшиеся полосы отправляются после штатного fence. Разрыв временной шкалы сбрасывает незакрытые наборы.
  Уже отправленные в кодировщик полосы отозвать нельзя. Публикации в сеть нет.
- `stripes-upload` загружает на GPU нужные строки с CPU через glTexSubImage2D для сравнения.
- `--verify-gpu` добавляет отдельное чтение RAW на GPU перед draw и сравнение строк после возврата слота.
  Это проверка содержимого RAW в отдельном dispatch. Она влияет на время и не проверяет каждый отсчёт фрагментного шейдера.
  `stripes-control` намеренно запускает вторую полосу раньше. При задержке GPU даже такое чтение может успеть получить готовые данные.
- `stripes-decode` декодирует AVC каждой полосы, сравнивает яркость строк на стыках и рядом. Итоги в log.txt по строке Decoded sets.
- Для проверки возраста пикселей `--pulse` чередует выдержки 4 и 1,5 мс по циклу из 15 кадров при постоянной заливке экрана.
  Нужна неподвижная освещённая сцена. Для кадров с ранней отправкой первой полосы `stripe_stats.py` сравнивает яркость
  верхней и нижней строк каждой декодированной полосы с выдержкой из Camera2 по PTS и SENSOR_TIMESTAMP.
  Счётчик mismatches фиксирует несовпадения класса яркости. Недостаточный контраст не считается успешной проверкой.
  Декодирование на том же устройстве меняет нагрузку и не включается в замеры задержки.

В gpu.csv метка pts_us общая для полос и получена при первом признаке готовности. Связь с sensor_ns устанавливается по слоту
после штатного acquire fence. ready_ns означает обнаружение изменения или досылку, queued_ns — возврат queueInputImage,
returned_ns — вход в обработку полученного RAW, bad_rows — количество отличающихся строк или −1 без проверки.
В packets.csv сохранены метки AVC, размер и флаги, в profile.csv время draw по таймеру GL.
stripe_stats.py выводит P50/P95/P99 в мс. По полосам идут номер, число результатов, времена готовности, подачи и AVC
от sensor_ns, затем разность AVC и returned_ns и число опережений. Для времени отброшены 30 первых и 5 последних кадров.
Ошибки RAW считаются за весь прогон. Все времена относятся к захвату и кодированию, без сети и показа.

### Оптическая проверка RAW60 ×4

Направить фронтальную камеру на отражение экрана. Метка должна менять яркость в левой половине кадра.
В каждом прогоне используется новый каталог.

```sh
python3 run.py "$serial" /tmp/mirror4 stripes-decode 1 24 --raw60 --stripes 4 --no-video --no-timer
python3 run.py "$serial" /tmp/mirrorae stripes-decode 1 24 --raw60 --stripes 4 --no-video --no-timer --ae
python3 stripe_optical.py /tmp/mirror4 /tmp/mirrorae
```

Отсчёт от present_ns экрана. Для каждой граничной строки берём первый кадр с изменением яркости
на половину перепада. По общему PTS связываем декодированную строку с меткой сенсора и событиями GPU.
cross — интерполированный момент перехода с учётом середины экспозиции и rolling shutter,
first — середина экспозиции строки в первом таком кадре, stripe — обнаружение готовности полосы,
RAW — штатный возврат буфера после fence, AVC — callback четвёртого энкодера, stripeAVC — выход кодера выбранной строки.
Последняя строка отчёта берёт для каждого переключения самое раннее обнаружение среди измеренных строк
и самый ранний выход AVC с изменением. Это оценка для широкой метки, локальный объект может попасть только в одну полосу.
Это проверка временной шкалы, физическое время свечения панели отдельно не измеряется.
