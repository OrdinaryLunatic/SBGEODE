# Geode OPL and MIDI telemetry

[На русском](#на-русском)

Use the existing AMIS multiplex number in AH and call INT 2Dh with AL = 03h
and the selector in BX. On success CF is clear, EDX contains 47454F31h
(GEO1) and EAX holds the unsigned 32-bit value. An unsupported selector sets
CF. The ABI version at 00h remains 2. Check support for the extension by
querying 26h. For a launcher that uses `NSEL` to scan from zero, pass
`-DNSEL=39` (decimal) to NASM to include 00h through 26h. The original 24-entry scan still works.

| BX (hex) | Measurement |
| --- | --- |
| 1E | Mixer blocks where active VMPU voices suppressed software OPL. |
| 1F | Suppressed blocks with at least one held melodic or percussion gate. |
| 20 | Suppressed blocks with only the OPL release tail pending. |
| 21 | Suppressed blocks with rhythm mode enabled but no held gate. |
| 22 | Longest uninterrupted run of suppressed output frames. Divide by 48 for milliseconds on Geode. |
| 23 | Gates observed in at least one suppressed block. Count each gate once per continuous hold within a suppression run. |
| 24 | Key-on transitions within MIDI windows. |
| 25 | Key-off transitions within MIDI windows. |
| 26 | Matched key-on and key-off transitions on the same gate within one MIDI window. |

A MIDI window starts when the mixer selects active VMPU voices with software
OPL enabled. It ends at the next non-MIDI mixing decision, or immediately
when VMPU is disabled, the bank is replaced or OPL is reset. Empty output
blocks do not advance the measurement. A silent MIDI voice still counts
while the synthesizer considers it active.

The gate counters track the key bit in registers B0h through B8h in both
banks and the five percussion bits of BDh while rhythm mode is set. A
repeated write with an unchanged gate does not count. These register
events can include silent voices, paired four-operator channels and
initialization writes. They cannot establish that a particular effect
would have been audible.

For a stable sample, 1Eh equals the sum of 1Fh, 20h and 21h modulo 2^32.
A pulse entirely between mixer calls can increase 26h with no change to
1Eh or 23h. A longer pulse can contribute to both 23h and 26h. Do not
add those two counts to estimate lost notes.

Reads do not clear the counters. Totals accumulate from installation and
wrap modulo 2^32. The maximum at 22h saturates at FFFFFFFFh and includes
the current run. For a per-game maximum, start with a fresh resident.
Selectors are read individually, so an interrupt can separate two reads.

Run `bash tests/check_vmpu.sh --with-opl` to exercise the linked driver.
[opl_midi.py](opl_midi.py) uses a test preset and virtual ports in Unicorn.

## На русском

[English version](#geode-opl-and-midi-telemetry)

### Телеметрия OPL и MIDI на Geode

Поместите назначенный драйверу номер мультиплексора AMIS в AH, значение 03h в AL и селектор в BX. Вызовите INT 2Dh. При успешном вызове флаг CF сброшен, EDX содержит 47454F31h (GEO1), а EAX содержит 32-разрядное беззнаковое значение. Для неподдерживаемого селектора драйвер устанавливает CF. Версия ABI по селектору 00h остаётся равной 2. Чтобы проверить поддержку расширения, запросите 26h. Если программа опроса использует `NSEL` и начинает с нуля, передайте NASM параметр `-DNSEL=39` (десятичное число) для чтения селекторов от 00h до 26h включительно. Прежний опрос 24 значений также поддерживается.

| BX (шестн.) | Что измеряется |
| --- | --- |
| 1E | Число блоков микшера, в которых активные голоса VMPU подавили программный синтез OPL. |
| 1F | Число таких блоков хотя бы с одним активным сигналом включения мелодического канала или ударного инструмента. |
| 20 | Число таких блоков, в которых оставалось только затухание звука OPL. |
| 21 | Число таких блоков с включённым режимом ударных без активных сигналов включения. |
| 22 | Самая длинная непрерывная серия выходных кадров с подавлением OPL. На Geode разделите значение на 48, чтобы получить миллисекунды. |
| 23 | Число сигналов включения, обнаруженных хотя бы в одном блоке с подавлением OPL. В пределах непрерывной серии блоков каждое непрерывное удержание учитывается один раз. |
| 24 | Число переходов в состояние «включено» в окнах MIDI. |
| 25 | Число переходов в состояние «выключено» в окнах MIDI. |
| 26 | Число пар включения и последующего выключения одного и того же сигнала в пределах одного окна MIDI. |

Окно MIDI начинается, когда при включённой программной эмуляции OPL микшер выбирает активные голоса VMPU. Оно заканчивается, когда микшер выбирает другой источник, либо сразу при отключении VMPU, замене банка или сбросе OPL. Пустые выходные блоки не увеличивают счётчики. Даже беззвучный голос MIDI учитывается, пока синтезатор считает его активным.

Счётчики отслеживают бит включения ноты в регистрах B0h–B8h обоих банков и пять битов ударных в регистре BDh при включённом режиме ударных. Повторная запись без изменения состояния сигнала не учитывается. События могут относиться к беззвучным голосам, спаренным каналам четырёхоператорного синтеза и записям при инициализации. По этим событиям нельзя установить, был бы слышен конкретный эффект.

Если между чтениями значения не менялись, 1Eh равен сумме 1Fh, 20h и 21h по модулю 2^32. Короткий импульс между вызовами микшера может увеличить 26h без изменения 1Eh и 23h. Более длинный импульс может увеличить и 23h, и 26h. Складывать эти два счётчика для оценки числа потерянных нот нельзя.

Чтение не обнуляет счётчики. Суммарные значения накапливаются с момента установки драйвера по модулю 2^32. Максимум по селектору 22h ограничен значением FFFFFFFFh и включает текущую серию. Для измерения максимума за одну игру начните с заново загруженного резидентного драйвера. Селекторы читаются по отдельности, поэтому между двумя чтениями возможно прерывание.

Для проверки собранного драйвера выполните `bash tests/check_vmpu.sh --with-opl`. Скрипт [opl_midi.py](opl_midi.py) использует тестовый пресет и виртуальные порты в Unicorn.
