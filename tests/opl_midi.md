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
| 1E | Mixer blocks where VMPU activity suppressed software OPL. |
| 1F | Suppressed blocks with at least one held melodic or percussion gate. |
| 20 | Suppressed blocks with only the OPL release tail pending. |
| 21 | Suppressed blocks with rhythm mode enabled but no held gate. |
| 22 | Longest uninterrupted run of suppressed output frames. Divide by 48 for milliseconds on Geode. |
| 23 | Gates observed in at least one suppressed block. Count each gate once per continuous hold within a suppression run. |
| 24 | Key-on transitions within MIDI windows. |
| 25 | Key-off transitions within MIDI windows. |
| 26 | Matched key-on and key-off transitions on the same gate within one MIDI window. |

A MIDI window starts when the mixer skips enabled software OPL because
VMPU is active. A block that mixes both sources ends the window, as does a
block without active MIDI. Disabling VMPU, replacing the bank or resetting
OPL ends it immediately. Empty blocks do not advance the measurement.
A silent but active MIDI voice can still suppress OPL under load.
Starting with 1.0.4, a nonzero final frame awaiting interpolation also counts as MIDI activity.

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


## Serial output counters

Starting with 1.0.3, query 40h to check for serial telemetry. Use individual selectors because the range after 26h has gaps. Reads do not drain the queue. Counters wrap at 32 bits. Delivery to the UART does not prove that an external receiver played an event.

| BX (hex) | Measurement |
| --- | --- |
| 40 | MIDI bytes accepted into the queue. |
| 41 | MIDI bytes written to the UART. |
| 42 | Peak queue depth in bytes. |
| 43 | Dropped MIDI bytes, including data discarded after overflow until a new status. |
| 44 | Pending MIDI bytes. |
| 45 | MIDI line status reads during queue service, excluding the extra polling loop. |
| 46 | Maximum number of polling attempts in one extra wait. |
| 47 | Extra waits stopped at a limit or by FFh. |
| 48 | Waiting for a new status after overflow. |
| 49 | Last extra wait ended without progress and set the timeout flag. |
| 4A | Debug bytes dropped from the bounded queue or discarded during reconfiguration. |
| 4B | Debug bytes written to the UART. |
| 4C | Pending debug bytes. |

Losing only F8h, FAh, FBh, FCh or FEh leaves 48h unchanged because these messages do not disrupt the running status. At a stable sample, 40h equals 41h plus 44h modulo 2^32. A real-time byte or F7h can pass while 48h is set. A status from 80h through F6h accepted into the queue clears 48h. A previous timeout suppresses extra polling only until transmission resumes. After progress, 49h can still show the previous timeout until another extra wait or MIDI port reinitialization. Check 44h separately. A zero depth alone does not establish that the last stop bit has left the UART.

## На русском

[English version](#geode-opl-and-midi-telemetry)

### Телеметрия OPL и MIDI на Geode

Поместите назначенный драйверу номер мультиплексора AMIS в AH, значение 03h в AL и селектор в BX. Вызовите INT 2Dh. При успешном вызове флаг CF сброшен, EDX содержит 47454F31h (GEO1), а EAX содержит 32-разрядное беззнаковое значение. Для неподдерживаемого селектора драйвер устанавливает CF. Версия ABI по селектору 00h остаётся равной 2. Чтобы проверить поддержку расширения, запросите 26h. Если программа опроса использует `NSEL` и начинает с нуля, передайте NASM параметр `-DNSEL=39` (десятичное число) для чтения селекторов от 00h до 26h включительно. Прежний опрос 24 значений также поддерживается.

| BX (шестн.) | Что измеряется |
| --- | --- |
| 1E | Число блоков микшера, в которых активность VMPU подавила программный синтез OPL. |
| 1F | Число таких блоков хотя бы с одним активным сигналом включения мелодического канала или ударного инструмента. |
| 20 | Число таких блоков, в которых оставалось только затухание звука OPL. |
| 21 | Число таких блоков с включённым режимом ударных без активных сигналов включения. |
| 22 | Самая длинная непрерывная серия выходных кадров с подавлением OPL. На Geode разделите значение на 48, чтобы получить миллисекунды. |
| 23 | Число сигналов включения, обнаруженных хотя бы в одном блоке с подавлением OPL. В пределах непрерывной серии блоков каждое непрерывное удержание учитывается один раз. |
| 24 | Число переходов в состояние «включено» в окнах MIDI. |
| 25 | Число переходов в состояние «выключено» в окнах MIDI. |
| 26 | Число пар включения и последующего выключения одного и того же сигнала в пределах одного окна MIDI. |

Окно MIDI начинается, когда микшер пропускает включённый программный OPL из-за активности VMPU. Блок с обоими источниками или без активного MIDI завершает окно. Отключение VMPU, замена банка или сброс OPL закрывают окно сразу. Пустые блоки не увеличивают счётчики. Под нагрузкой даже беззвучный активный голос MIDI может подавлять OPL. Начиная с 1.0.4 последний ненулевой кадр, для которого ещё нужна интерполяция, также учитывается как активность MIDI.

Счётчики отслеживают бит включения ноты в регистрах B0h–B8h обоих банков и пять битов ударных в регистре BDh при включённом режиме ударных. Повторная запись без изменения состояния сигнала не учитывается. События могут относиться к беззвучным голосам, спаренным каналам четырёхоператорного синтеза и записям при инициализации. По этим событиям нельзя установить, был бы слышен конкретный эффект.

Если между чтениями значения не менялись, 1Eh равен сумме 1Fh, 20h и 21h по модулю 2^32. Короткий импульс между вызовами микшера может увеличить 26h без изменения 1Eh и 23h. Более длинный импульс может увеличить и 23h, и 26h. Складывать эти два счётчика для оценки числа потерянных нот нельзя.

Чтение не обнуляет счётчики. Суммарные значения накапливаются с момента установки драйвера по модулю 2^32. Максимум по селектору 22h ограничен значением FFFFFFFFh и включает текущую серию. Для измерения максимума за одну игру начните с заново загруженного резидентного драйвера. Селекторы читаются по отдельности, поэтому между двумя чтениями возможно прерывание.

Для проверки собранного драйвера выполните `bash tests/check_vmpu.sh --with-opl`. Скрипт [opl_midi.py](opl_midi.py) использует тестовый пресет и виртуальные порты в Unicorn.

### Счётчики последовательного вывода

Начиная с 1.0.3 для проверки наличия телеметрии последовательного порта запросите 40h. Обращайтесь к отдельным селекторам, поскольку после 26h есть пропуски. Чтение не продвигает очередь. Счётчики циклические, по 32 бита. Передача в UART не подтверждает воспроизведение события внешним приёмником.

| BX (шестн.) | Измерение |
| --- | --- |
| 40 | Байты MIDI, принятые в очередь. |
| 41 | Байты MIDI, записанные в UART. |
| 42 | Наибольшая глубина очереди в байтах. |
| 43 | Потерянные байты MIDI, включая данные, отброшенные после переполнения до нового статуса. |
| 44 | Байты MIDI, ожидающие отправки. |
| 45 | Чтения состояния линии MIDI при обслуживании очереди, без дополнительного цикла опроса. |
| 46 | Наибольшее число попыток опроса за одно дополнительное ожидание. |
| 47 | Дополнительные ожидания, завершённые по пределу или при FFh. |
| 48 | Ожидание нового статуса после переполнения. |
| 49 | Последнее дополнительное ожидание завершилось без продвижения и установило флаг тайм-аута. |
| 4A | Байты отладки, потерянные из-за ограничения очереди или отброшенные при перенастройке. |
| 4B | Байты отладки, записанные в UART. |
| 4C | Байты отладки, ожидающие отправки. |

Потеря только F8h, FAh, FBh, FCh или FEh не меняет 48h, поскольку эти сообщения не нарушают running status. При неизменных показаниях 40h равно сумме 41h и 44h по модулю 2^32. При установленном 48h могут пройти байт реального времени или F7h. Принятый в очередь статус от 80h до F6h сбрасывает 48h. Предыдущий тайм-аут подавляет дополнительный опрос только до возобновления отправки. После возобновления передачи 49h может показывать предыдущий тайм-аут до следующего дополнительного ожидания или повторной инициализации порта MIDI. Проверяйте 44h отдельно. Нулевая глубина сама по себе не подтверждает выход последнего стоп-бита из UART.
