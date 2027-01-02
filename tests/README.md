# SBGEODE regression tests

[На русском](#на-русском)

Run the commands from the repository root on Linux. The automated tests use synthetic input and emulated I/O. They require no DOS installation, game files or serial connection.

## Host checks

Use Bash, Python 3, GCC and G++ with the undefined behavior sanitizer (UBSan). GitHub Actions checks shell syntax, compiles the Python scripts and runs these three tests on pushes, pull requests and manual runs.

```sh
bash tests/arithmetic.sh
bash tests/filters.sh
bash tests/direct_dac.sh
```

- `arithmetic.sh` builds the DC blocker from `main.c` and exercises DBOPL percussion in mono and stereo. A sanitizer report fails the test.
- `filters.sh` compares split and contiguous output from the driver's resampling and filtering code. Over ten minutes at 11,025 and 44,100 Hz, linear and eight-tap resampling must consume the expected number of input frames within one frame, including lookahead. The test also checks stereo isolation, high-frequency rejection and 16-bit saturation.
- `direct_dac.sh` checks queue bounds and sample order under UBSan. On overflow the queue retains the first 1,024 samples until drained.

## DJGPP and Unicorn

`tests/cs5536.py` runs 18 cases in the linked executable. It checks CS5536 (`1022:2093`) before experimental CS5535 (`100B:002E`), automatic and explicit selection, model names, `/SCL` cleanup and PCI command restoration. It covers missing PCI BIOS, unrelated IDs, an invalid index, bad BAR or IRQ, codec errors and DMA allocation failure. The model supplies PCI BIOS responses, port I/O and DMA memory. It does not establish playback on a physical CS5535. The PCM fixture uses addresses from `0xE4000` in emulated memory to avoid overwriting resident code. These are test addresses only.

Run this suite locally. Use a full Git checkout with the `v1.0` tag, DJGPP GCC 12.2.0 (prefix `i586-pc-msdosdjgpp-`), NASM 2.16.03, GNU Make, host GCC and Python 3 with Unicorn 2.1.4. Keep Python assertions enabled.

```sh
python3 -B tests/build_deps.py
bash tests/check_vmpu.sh --with-opl
```

1. `build_deps.py` works on an isolated copy. It checks that header, makefile, compiler and compilation flag changes rebuild the affected objects. Linker flag changes must preserve the objects. Changing only `V` must leave the objects and executable untouched. If you replace tools at the same paths, run `make distclean` in `src` before rebuilding.
2. `check_vmpu.sh` builds `v1.0` in `baseline` and the working tree in `fixed`. The zero-frame test expects 30 divide errors on the control and none on the current build. The synthesized PCM hashes must match. The suite also checks TSR updates and recovery, AMIS, BLASTER, VDMA, EOP and [OPL and MIDI telemetry](opl_midi.md). The suite covers polling during oversized SysEx, a delayed Note Off on the last MPU command or read, concurrent FM and MIDI, simulated IRQ gaps, DMA wrap and failed mappings. The `--with-opl` option adds the FM runtime comparison.
3. `tsr_reconfigure.py` checks AL, the MPU busy bit, delayed Note Off and SysEx, a lost clock inside running status, port changes while data is pending, THRE versus TEMT and protection of the UART divisor during MIDI and debug output in RM and PM. It uses a simulated UART. Verify actual FIFO depth independently before enabling `COM1_FIFO16=1`.

The 1.0.5 test `release_budget.py` checks the remaining release time after Note Off, All Sound Off and exclusive group changes. It covers the 10 ms fallback for a zero release parameter, short tails, odd buffer sizes and four polyphony limits. The forced budget models an overloaded period.

`controller_reset.py` checks all 16 SoundFont channels. CC121 centers pitch bend on its channel. The queued MPU Stop command resets controllers on all channels. Both keep the configured bend range and tuning. The test measures the sounding note and the next one, and checks volume, pan and RPN deselection.

The `period_recovery.py` test shifts one IRQ across a 32-interval boundary. The VMPU budget estimate falls immediately on a lower average. A rise requires eight consecutive higher averages, uses their minimum and is limited to 1/64 of the nominal period per step. A timing discontinuity restarts the recovery window. The test checks the resulting voice count.

The `first_irq.py` test queues 19 voices at the start of playback. When the first refill at 48 kHz requests at least 432 frames and the full render would cost voices, the synth starts in the final 192 to 288 frames. This can delay the first attack by the length of the preceding part, 6.5 ms in the 538-frame test. The test compares the preserved PCM prefix and the next two periods and checks light and already sounding voices and the time limit.

The 1.0.6 test `natural_release.py` compares the PCM and surviving voices with an unlimited render when natural releases fit the period. It checks one or two layers per note, quiet attacks and a budget one voice-frame below the required amount.

The 1.0.4 tests run the embedded XMS filter and inject a failed release of the temporary reservation. They check address bit 16 on 16-bit DMA channels, single-cycle PCM restarted by the guest, SoundFont selection at one-cycle budget boundaries and shared stereo mixing costs, including convergence of the cost estimate and the absence of x87 saves for an incomplete MIDI message. `vmpu_odd.py` compares split and continuous output at the end of a short note, checks clipping in both directions and verifies that a buffered frame alone cannot trigger voice stealing. The XMS test uses the matching `xmslow.bin` copied by the script. Simulated clocks test decisions only.

## Repeating individual tests

Replace the example path below with the directory printed after `Builds and logs in` on the first line of `check_vmpu.sh`. Keep the stripped `SBGEODE.EXE`, `link.map` and `symbols.txt` from the same build together. Check the SHA-256 of the executable because different builds can share a version string.

```sh
build='/tmp/sbgeode-check-XXXXXX'
python3 -B tests/specific_eoi.py "$build/fixed"
python3 -B tests/irq_window.py "$build/fixed"
python3 -B tests/dsp_auto.py "$build/fixed"
python3 -B tests/pcm_switch.py "$build/fixed"
python3 -B tests/direct_dac.py "$build/fixed"
python3 -B tests/dsp_pending.py "$build/fixed"
python3 -B tests/dma_pause.py "$build/fixed"
python3 -B tests/pcm_history.py "$build/fixed"
python3 -B tests/pcm_tail.py "$build/fixed"
for t in xmslow xms_release dma_high pcm_chain voice_budget irq_idle mix_cost cost_decay vmpu_odd release_budget natural_release controller_reset period_recovery first_irq; do
    python3 -B "tests/$t.py" "$build/fixed" || break
done
```

- The PIC checks cover IRQ 5, 7 and 9 on both `/VIRQ` routes, including ACK, EOI and the next DMA refill. The `irq_window.py` test installs the real-mode callback with two relocated HDPMI layouts and checks the pending far call, normal interrupt frame, signature mismatches and vector restoration.
- The DSP checks cover commands 45h and 47h before and after auto-init exit, mismatched widths, repeated commands, pending commands and pause combinations. Direct DAC output is deferred during DMA.
- PCM tests switch from mono on DMA 1 (D1) to stereo on DMA 5 (H5) during a guest interrupt, check period completion at very low rates and verify silence padding for a missing stereo channel. `pcm_history.py` uses host GCC to build the filter tables from the current sources and compares them with the DJGPP reference at 48 kHz.

## Hardware verification

Unicorn models DOS, DPMI, the controllers and the guest handler. Measure timing separately on the target Geode. Check the actual TSR and BLASTER settings, exit codes, PCM continuity, unknown DSP commands (S18) during playback, ISR latency and EOP errors. Compare recordings with identical IRQ, DMA and `/VIRQ` settings. Results apply to the tested platform.

## На русском

[English version](#sbgeode-regression-tests)

Запускайте команды из корневого каталога репозитория под Linux. Автоматические тесты используют синтетические данные и эмулируют операции ввода-вывода. Устанавливать DOS, подключать последовательный порт и подготавливать файлы игр не требуется.

### Проверки на хосте

Нужны Bash, Python 3, GCC и G++ с поддержкой проверки неопределённого поведения (UBSan). При отправке изменений, создании и обновлении запросов на слияние и ручном запуске GitHub Actions проверяет синтаксис сценариев оболочки, компилирует скрипты Python и запускает три теста.

```sh
bash tests/arithmetic.sh
bash tests/filters.sh
bash tests/direct_dac.sh
```

- `arithmetic.sh` собирает фильтр постоянной составляющей из `main.c` и проверяет синтез ударных DBOPL в моно и стерео. При срабатывании UBSan тест завершается ошибкой.
- `filters.sh` сравнивает результаты ресемплинга и фильтрации в драйвере при обработке звука по частям и целиком. За десять минут при 11 025 и 44 100 Гц расход входных кадров для линейного и восьмиточечного ресемплинга должен отличаться от расчётного не более чем на один кадр с учётом чтения вперёд. Тест также проверяет разделение стереоканалов, подавление высоких частот и ограничение сигнала в пределах 16 бит.
- `direct_dac.sh` проверяет границы очереди и порядок отсчётов под UBSan. При переполнении очередь сохраняет первые 1 024 отсчёта до выгрузки.

### DJGPP и Unicorn

`tests/cs5536.py` выполняет 18 сценариев на связанном машинном коде. Проверяются приоритет CS5536 (`1022:2093`) перед экспериментальным CS5535 (`100B:002E`), автоматический и явный выбор, названия моделей, освобождение ресурсов после `/SCL` и восстановление командного регистра PCI. Проверены отсутствие PCI BIOS, посторонние идентификаторы, неверный индекс, некорректные BAR или IRQ, ошибка кодека и отказ выделения памяти DMA. Модель имитирует ответы PCI BIOS, ввод и вывод через порты и память DMA. Воспроизведение на физическом CS5535 она не подтверждает. В эмуляторе данные PCM размещены начиная с `0xE4000`, чтобы исключить перезапись кода резидента. Эти адреса используются только в тестах.

Запускайте эти тесты локально. Нужны полная копия Git-репозитория с тегом `v1.0`, DJGPP GCC 12.2.0 (префикс `i586-pc-msdosdjgpp-`), NASM 2.16.03, GNU Make, GCC для хоста и Python 3 с Unicorn 2.1.4. Не отключайте проверки утверждений Python.

```sh
python3 -B tests/build_deps.py
bash tests/check_vmpu.sh --with-opl
```

1. `build_deps.py` работает с отдельной копией исходников. Тест проверяет пересборку затронутых объектных файлов при изменении заголовков, makefile, компилятора и параметров компиляции. Изменение параметров компоновщика должно сохранять объектные файлы. Изменение только `V` должно сохранять и объектные файлы, и исполняемый файл. Если вы заменили инструменты по тем же путям, перед пересборкой выполните `make distclean` в каталоге `src`.
2. `check_vmpu.sh` собирает `v1.0` в каталоге `baseline`, а текущую рабочую копию в `fixed`. Тест обработки нулевого числа кадров ожидает 30 ошибок деления в контрольной версии и ни одной в текущей. Хеши синтезированного PCM должны совпасть. Набор тестов также проверяет изменение настроек TSR и восстановление после ошибок, AMIS, BLASTER, VDMA, EOP и [телеметрию OPL и MIDI](opl_midi.md#на-русском). Набор охватывает опрос при слишком длинном SysEx, досылку Note Off при последней команде или чтении MPU, совместное звучание FM и MIDI, имитацию пауз IRQ, переход через границу DMA и отказы отображения памяти. Параметр `--with-opl` добавляет сравнение работы FM-синтезатора.
3. `tsr_reconfigure.py` проверяет AL, бит занятости MPU, отложенную передачу Note Off и SysEx, потерю тактового байта в команде с running status, смену порта при непустой очереди, различие THRE и TEMT и защиту делителя UART при выводе MIDI и отладки в RM и PM. Тест использует модель UART. Перед включением `COM1_FIFO16=1` отдельно проверьте фактическую вместимость FIFO.

Тест версии 1.0.5 `release_budget.py` проверяет остаток затухания после Note Off, All Sound Off и смены нот в одной исключающей группе. Он охватывает подстановку 10 мс при нулевом параметре затухания, короткие затухания, нечётные размеры буфера и четыре предела полифонии. Принудительный бюджет моделирует перегруженный период.

Тест `controller_reset.py` охватывает все 16 каналов SoundFont. CC121 возвращает колесо высоты тона в центр на своём канале. Команда Stop из очереди MPU сбрасывает контроллеры на всех каналах. Обе команды сохраняют заданный диапазон изменения высоты тона и настройку строя. Тест измеряет частоту текущей и следующей ноты, проверяет громкость, панораму и отмену выбора RPN.

Тест `period_recovery.py` сдвигает одно прерывание через границу блоков по 32 интервала. При меньшем среднем значении оценка периода для бюджета VMPU снижается сразу. Для увеличения нужны восемь последовательных средних выше текущей оценки. Берётся их минимум, шаг ограничен 1/64 номинального периода. После разрыва отсчёт восстановления начинается заново. Тест проверяет итоговое число голосов.

Тест `first_irq.py` ставит в очередь 19 голосов при запуске. Если первое заполнение при 48 кГц требует не менее 432 кадров и для синтеза всего блока пришлось бы снять голоса, синтез начинается в последних 192–288 кадрах. Первая атака может сдвинуться на длину начальной части блока, в тесте на 538 кадров это 6,5 мс. Тест сравнивает сохранённую начальную часть PCM и два следующих периода, проверяет малую нагрузку, уже звучащие голоса и ограничение времени.

Тест версии 1.0.6 `natural_release.py` сравнивает PCM и оставшиеся голоса с результатом синтеза без ограничения, когда естественные затухания укладываются в период. Проверяются один или два слоя на ноту, тихие атаки и бюджет на один кадр одного голоса меньше необходимого.

Тесты 1.0.4 выполняют встроенный фильтр XMS и моделируют отказ при освобождении временного блока. Они проверяют бит 16 адреса на 16-битных каналах DMA, повторный запуск одиночной передачи PCM из обработчика игры, отбор голосов SoundFont на границе бюджета в один такт, общие затраты на сведение стерео, сходимость оценки затрат и отсутствие сохранения x87 при неполном MIDI-сообщении. `vmpu_odd.py` сопоставляет непрерывный и блочный вывод в конце короткой ноты, проверяет ограничение уровня в обоих направлениях и отсутствие досрочного снятия голосов при выдаче одного готового кадра. Для теста XMS скрипт копирует соответствующий сборке `xmslow.bin`. Модельные часы проверяют только принимаемые решения.

### Повторный запуск отдельных тестов

Замените путь в примере на каталог, который `check_vmpu.sh` выводит в первой строке после `Builds and logs in`. Храните вместе `SBGEODE.EXE` без отладочных символов, `link.map` и `symbols.txt` одной сборки. Сверяйте SHA-256 исполняемого файла, поскольку у разных сборок может совпадать строка версии.

```sh
build='/tmp/sbgeode-check-XXXXXX'
python3 -B tests/specific_eoi.py "$build/fixed"
python3 -B tests/irq_window.py "$build/fixed"
python3 -B tests/dsp_auto.py "$build/fixed"
python3 -B tests/pcm_switch.py "$build/fixed"
python3 -B tests/direct_dac.py "$build/fixed"
python3 -B tests/dsp_pending.py "$build/fixed"
python3 -B tests/dma_pause.py "$build/fixed"
python3 -B tests/pcm_history.py "$build/fixed"
python3 -B tests/pcm_tail.py "$build/fixed"
for t in xmslow xms_release dma_high pcm_chain voice_budget irq_idle mix_cost cost_decay vmpu_odd release_budget natural_release controller_reset period_recovery first_irq; do
    python3 -B "tests/$t.py" "$build/fixed" || break
done
```

- Проверки PIC охватывают IRQ 5, 7 и 9 при обоих вариантах `/VIRQ`, включая ACK, EOI и следующее пополнение буфера DMA. Тест `irq_window.py` устанавливает обработчик реального режима при двух вариантах размещения HDPMI и проверяет ожидающий дальний вызов, обычный кадр прерывания, несовпадение сигнатур и восстановление вектора.
- Проверки DSP охватывают команды 45h и 47h до и после выхода из режима автоинициализации, несовпадение разрядности, повторные и незавершённые команды и сочетания команд паузы. Во время DMA вывод Direct DAC откладывается.
- Тесты PCM во время гостевого прерывания переключают монофонический вывод через DMA 1 (D1) на стереофонический через DMA 5 (H5), проверяют завершение периодов при очень низких частотах и дополнение отсутствующего стереоканала тишиной. Скрипт `pcm_history.py` с помощью GCC хоста собирает таблицы фильтра из текущих исходников и сверяет их с эталоном DJGPP для 48 кГц.

### Проверка на оборудовании

Unicorn моделирует службы DOS и DPMI, контроллеры и гостевой обработчик. Задержки измеряйте отдельно на целевом Geode. Проверьте фактические настройки TSR и BLASTER, коды завершения, непрерывность PCM, неизвестные команды DSP (S18) при воспроизведении, задержки ISR и ошибки EOP. Сравнивайте записи при одинаковых настройках IRQ, DMA и `/VIRQ`. Результаты относятся к проверенной платформе.
