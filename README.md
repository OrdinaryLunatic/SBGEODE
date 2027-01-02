# SBGEODE

**SBGEODE is a resident Sound Blaster emulator for DOS on Geode systems with CS5536 or experimental CS5535 support.** Tests of the CS5535 used a model. Playback on physical CS5535 hardware is unverified. When a game programs the Sound Blaster DSP and an ISA DMA channel, SBGEODE traps the port writes, reads the sample data from the game's buffer and raises the virtual Sound Blaster IRQ at the DSP block boundary. OPL register writes feed the FM synthesizer. The mixer combines PCM and FM with optional SoundFont MIDI and feeds the result to the detected Geode AC’97 controller.

On the Geode, the playback interrupt can arrive while DOS is busy changing video modes. SBGEODE uses a four-period DMA ring and moves a single end-of-period marker as playback advances. That gives the controller queued samples to play through a short delay in interrupt service. On the game side, the virtual sound IRQ can reach a real-mode handler even when the game itself runs under a 32-bit DOS extender.

We checked the analog output of a **500 MHz Geode LX with a CS5536 and a Realtek ALC203 codec**. Recordings cover FM with digital effects, speech streamed from XMS, General MIDI through SoundFont banks, and tracker playback through the emulated DSP. [Hardware results by sound system](#audio-systems-exercised-on-hardware)

[Download SBGEODE 1.0.6 for DOS](https://github.com/OrdinaryLunatic/SBGEODE/releases/download/v1.0.6/SBGEODE-1.0.6.zip) · [ZIP checksum](https://github.com/OrdinaryLunatic/SBGEODE/releases/download/v1.0.6/SHA256SUMS) · [Полная версия на русском](#на-русском)

## Changes in 1.0.6

**SoundFont voices.** The mixer now accounts for the internal 64-frame block in which a fading voice ends. When all layers fit the available time, the mixer can keep quiet attacks that it used to cut. After an unusually short interrupt interval lowers the estimated period, the estimate can recover gradually as the timing stabilizes. The voice limit, `/MSHARE` and other defaults are unchanged. Heavy loads can still shorten notes.

**First MIDI notes.** This applies to any game using SoundFont, only on the first synthesis of queued notes after enabling the synth or replacing the bank. At 48 kHz, if the first refill with queued notes needs at least 432 frames and synthesizing the whole block would exceed the budget, SoundFont starts in the last 192–288 frames. Earlier PCM stays intact. This can preserve more voices at the cost of a later first attack. In a diagnostic replay of a late refill from DOOM with TIMGM6, the synth kept 19 of 19 voices instead of 4. The 312-frame prefix in this example corresponds to a delay of 6.5 ms. The delay depends on the refill size and the time available.

**Pitch bend.** Reset All Controllers (CC121) centers pitch bend on its SoundFont channel. The queued MPU Stop command does so on all channels. This corrects the pitch of sounding and subsequent notes while preserving the configured bend range and tuning.

## Changes in 1.0.5

**SoundFont under load.** With the release time set to zero, the synthesizer uses a fade of about 10 ms. The mixer used to assume that the voice would finish within 64 internal frames. It now checks how many frames actually remain after Note Off, All Sound Off (CC120) or a new note in the same exclusive group. This helps the mixer stay within its time budget.

**Voice selection.** When choosing which notes to shorten, the mixer reuses the last rendered gain only if it still matches the requested level. The voice limit, `/MSHARE` and all other defaults are unchanged. Dense passages can still shorten notes.

## Changes in 1.0.4

**XMS and DMA.** The switches and defaults are unchanged. With `/XMSLOW`, the driver rejects XMS lock addresses below 1 MiB. It retries a failed release of the temporary reservation once and stops installation if the retry fails. A game that truncates a DMA address above 16 MiB still loses the high bits. On 16-bit DMA channels the word address now supplies bit 16. When a game restarts single-cycle PCM in its IRQ handler, the new transfer can use the rest of the current audio period.

**SoundFont.** The mixer accounts for release tails before rounding the budget to whole voices and charges stereo interpolation once per frame. When a block ends on an odd frame, playing the buffered frame alone no longer triggers voice stealing. The mixer also finishes the last note’s interpolation after its voice stops. The activity check skips the x87 save when no complete MIDI message is waiting.

**OPL with MIDI.** For blocks of up to 288 frames, the mixer can include up to 2 held melodic FM keys at 350 MHz or faster if less than 2.4 ms has elapsed since the interrupt began. At 450 MHz or faster it can include 3 or 4 keys if less than 1.5 ms has elapsed. Rhythm mode, more keys or overload protection can still suppress FM. Digital effects remain available.

## Updating from 1.0.5, 1.0.4, 1.0.3, 1.0.2 or 1.0.1

**Geode AC’97.** The driver looks for the hardware-tested CS5536 (PCI `1022:2093`) first. Only if absent does it look for the CS5535 (PCI `100B:002E`). Both use the same driver. No special switch is needed. Installation stops if no matching controller is found or initialization fails. Other sound cards are unsupported. Software OPL, SoundFont and serial MIDI remain available.

Replace `SBGEODE.EXE` and reboot DOS before loading the new driver. Keep your Sound Blaster settings and `BLASTER`. Remove nonzero `/SCFM` and `/SCMPU` settings. Check the controller with `/SCL` before installation. If you change the resident configuration from a batch file, check the [return codes](#command-line-options) before starting the application.

**SoundFont.** The synth discards oversized unfinished SysEx messages so the sender can resume. Long SysEx payloads remain unsupported. When the voice budget shrinks, the synth releases whole groups of layers. Dense passages can still delay or shorten notes.

**Timing and DMA.** The mixer excludes long interruptions from its estimate of available synthesis time. Firmware can still interrupt sound during a video mode switch. PCM now follows the requested rate even near 48000 Hz. The emulated DMA address wraps within its 64 or 128 KiB bank. If the memory mapping fails, PCM contributes silence and the DSP identification command skips the write. A truncated DMA address cannot identify an XMS buffer above 16 MiB.

**Serial MIDI since 1.0.3.** The driver preserves AL on writes to the MPU ports and limits the time spent polling a busy UART. Unsent bytes stay in order in a 4096-byte queue. The driver retries on audio interrupts and MPU access, including commands and data reads. This allows the last byte of a Note Off to leave after a game stops writing. If service stops as well, the byte must wait. A read of FFh or an open divisor latch (DLAB) pauses transmission. No extra IRQ is required.

For serial output, dedicate the UART to SBGEODE and use a compatible 38400 baud 8N1 receiver. Honour the MPU busy bit (40h) when sending data. It is set at 2 queued bytes. Software that ignores it can lose data when the queue fills, including the final F7h of a SysEx message. Losing just a MIDI clock (F8h) does not invalidate running status. A pending note can still end when the next data byte is accepted. If the port stays unavailable, a program waiting for readiness may stall. Restore the connection and let the queue drain before changing the MIDI port. A busy route change can be rejected. Do not share the port with a mouse, console or debugger.

Serial debugging uses a separate 256-byte queue. Excess log bytes can be dropped. With `/DBG` on a serial port, `/MDBG=0` selects 9600 baud and levels 1 and 2 select 115200 baud, including after a resident update. An open divisor latch pauses debug output too.

**Check your MIDI voice limit.** Version 1.0.1 could report 64 voices even when a different limit was requested, and the synthesizer could exceed the setting. Starting with 1.0.2, `/VMPU` and `/VMPU=1` select 128 voices. Use `/VMPU=64` to cap playback at 64. Explicit limits from 32 to 256 are enforced. MIDI synthesis remains off by default.

[Version 1.0.2](https://github.com/OrdinaryLunatic/SBGEODE/releases/tag/v1.0.2) fixes an XM playback crash on affected HDPMI32i builds, restores IRQ 9 delivery and corrects DMA pause, restart and buffer handling. OPL timers now report the correct status through the real-mode QEMM interface. Large MIDI bursts leave time for PCM mixing.

## Requirements and first run

**MS-DOS 6.22 is the primary platform for SBGEODE.** Operation has also been confirmed on FreeDOS and MS-DOS 7.1. The physical MS-DOS 6.22 tests used JemmEx 5.87, QPIEMU and HDPMI32i.

| Application | Required services |
| --- | --- |
| Real-mode DOS | I/O trapping through JemmEx or Jemm386 with QPIEMU loaded, or through a compatible QEMM installation. JemmEx supplies both XMS and expanded-memory services. With Jemm386, load a separate XMS manager such as HIMEMX first. |
| 32-bit protected-mode DOS | HDPMI32i supplies protected-mode I/O trapping. The DOS extender must run the application through DPMI for this path to work. |
| Both types | Configure the real-mode memory manager at boot and load HDPMI32i before SBGEODE. |

Load JemmEx or Jemm386 in `CONFIG.SYS`. Extract `SBGEODE.EXE` and put it, JLOAD and HDPMI32i on the DOS `PATH`. Run the following once after boot from the directory containing `QPIEMU.DLL`, or give JLOAD the full path to the DLL.

```dos
JLOAD.EXE QPIEMU.DLL
HDPMI32I.EXE -r -x
SET BLASTER=A220 I5 D1 H5 T6
SBGEODE.EXE /T=6
```

| Audio interface | Application and driver settings |
| --- | --- |
| Digital effects and speech | **Sound Blaster 16**, address **220h**, IRQ **5**, 8-bit DMA **1**, 16-bit DMA **5**. For an older title that only offers SB Pro, select **Sound Blaster Pro** and start SBGEODE with `/T=4`. |
| FM music | **AdLib** or **OPL** at port **388h**. |
| General MIDI music | Select **General MIDI / MPU-401** at **330h**. Supply a SoundFont 2 bank and start the driver with `SBGEODE.EXE /T=6 /VMPU=1 /VMSF=C:\MIDI\BANK.SF2` for up to 128 voices. Without `/VMSF`, the driver looks for `SBEMUSF.SF2`. |

**Start with the default XMS setting.** Speech and effects can play directly from XMS whenever the allocated sample buffer fits below 16 MiB. If FM music plays but digital voices or effects are missing or garbled, first check the game's digital device, IRQ and DMA settings. If those match, reboot and try `SBGEODE.EXE /T=6 /XMSLOW` as the first driver invocation. The switch changes where legacy XMS clients can allocate memory. It can help one program and leave too little free memory below 16 MiB for another.

Run `SBGEODE.EXE` without arguments to inspect the resident settings. Use `SBGEODE.EXE /?` for help.

Download the memory managers from their project pages. [Jemm and QPIEMU](https://github.com/Baron-von-Riedesel/Jemm) · [HDPMI32i](https://github.com/crazii/HX)

## Command-line options

<details>
<summary>Sound Blaster settings, mixer controls, MIDI and compatibility switches</summary>

**Defaults before reading `BLASTER`**

`/A=220 /I=5 /D=1 /H=5 /T=5 /P=330 /RM=1 /PM=1 /OPL=1 /FMQ=0 /VIRQ=1 /FIXTC=1`

`/VOL=100 /SFXVOL=100 /FILT=2 /SWAP=0 /K=22050 /O=1 /MSHARE=10 /VMPU=0 /VMSF=sbemusf.sf2`

`/MCOM=9 /DBG=0 /MDBG=0 /XMSLOW=0 /SC=0 /SCFM=0 /SCMPU=0`

These are reference values. At installation, `BLASTER` can supply A, I, D, H, T and P. Explicit switches take precedence. The quick start selects `/T=6` for SB16. The one-time actions `/SCL`, `/COML` and `/R` are off unless requested.

| Option | What it controls |
| --- | --- |
| `/A`, `/I`, `/D`, `/H` | Emulated base address (220h or 240h), IRQ (5, 7 or 9), 8-bit DMA (0, 1 or 3), and 16-bit DMA (5, 6 or 7). These can also be supplied through `BLASTER`. |
| `/T` | Sound Blaster type. Values 1–3 select the early SB types, 4–5 select SB Pro types, and 6 selects SB16. |
| `/RM`, `/PM` | Enable or disable real-mode and protected-mode support independently. For example, `/RM=0` selects a protected-mode-only configuration. |
| `/NOVCPI` | Disable VCPI in Jemm after loading. Use this when an extender chooses VCPI ahead of DPMI. Omitting this switch leaves Jemm unchanged. An explicit `/NOVCPI=0` sent to a resident requests VCPI on. On first installation, 0 leaves VCPI unchanged. |
| `/XMSLOW` | Limit new legacy XMS allocations to blocks entirely below 16 MiB. Off by default. Select this at the first driver invocation after boot. |
| `/VOL`, `/SFXVOL` | Master volume and digital-effects volume, each 0–100. Lower `/SFXVOL` to reduce effects while preserving the FM level. |
| `/OPL`, `/FMQ` | Enable or disable FM emulation. FM quality 0 selects the synthesis rate automatically (half rate below 450 MHz), 1 forces half rate and 2 forces full rate. |
| `/K`, `/O` | Geode accepts and reports the requested rate (`/K` from 4000 to 192000 Hz, default 22050) and output (`/O=0` or `1`, default 1) for compatibility with existing batch files. Output stays at 48 kHz with the same routing. Changing only these settings during playback leaves the card and FM synthesis running. |
| `/R` | Restart the resident audio driver once. Stop PCM playback first. The driver rejects the entire request if PCM is busy, even when `/R` is combined with `/K` or `/O`. |
| `/FILT`, `/SWAP` | PCM filtering and stereo channel order. Level 0 uses linear interpolation. Level 1 adds a low-pass filter at input rates up to 24 kHz. Level 2 uses eight-tap sinc interpolation. `/SWAP=1` reverses PCM only, and `/SWAP=2` reverses the entire mix. |
| `/FIXTC`, `/VIRQ` | Correct legacy DSP time constants for common sample rates, and select the virtual sound IRQ route. `/VIRQ=1` uses the real-mode vector for protected-mode clients with a real-mode sound handler. `/VIRQ=0` uses the protected-mode vector. |
| `/P` | MPU-401 uses two consecutive ports, 330h and 331h by default. Use `/P=0` to disable the MPU-401. Choose a free pair with a base no higher than FFFEh. The driver checks both ports against SB, OPL, DMA, PIC and serial ports. In real mode 388h is reserved even with `/OPL=0` because QEMM handles timer reads there. |
| `/MCOM`, `/DBG` | Values 1–4 select COM1–COM4. An explicit UART base must be a multiple of 8 between 100h and FFF8h, for example `/MCOM=3F8`. MIDI and debugging require separate 8-port blocks. COM numbers and explicit addresses pointing to the same UART conflict. By default `/MCOM=9` enables the MPU interface without serial output. A serial mouse can keep using its COM port unless you assign it to SBGEODE. `/DBG=0` selects the console. With `/MCOM=0` the MPU interface requires software synthesis. You cannot combine serial MIDI output with enabled `/VMPU`. The CS5536 has no built-in MIDI synthesizer. |
| `/VMPU` | Software MIDI synthesis is off on first load unless enabled. `/VMPU` and `/VMPU=1` enable it with a limit of 128 voices. `/VMPU=0` disables it. Set 32–256 explicitly to choose a different limit. For example, `/VMPU=64` caps playback at 64 voices. |
| `/VMSF` | Select a SoundFont 2 bank. A single note can use several voices. The synth reserves 256 voice slots so you can change the limit without reloading the bank. |
| `/MSHARE` | Set the time budget for MIDI synthesis to 4–14 sixteenths of an audio period (default 10). Under load the driver can cut notes even below the voice limit. A smaller budget leaves more CPU time for the application. |
| `/SCL`, `/SC`, `/SCFM`, `/SCMPU` | Before installation, `/SCL` reports the detected model and closes the device. The CS5535 is labelled `Geode CS5535 (experimental)`. Check the printed result. Even a successful listing returns 1. Use `/SC=0` for automatic detection or `/SC=1` for the first match. The index does not select a chip model. Remove nonzero `/SCFM` and `/SCMPU` settings from batch files. These options accept only 0 for compatibility. |
| `/COML` | List the available COM ports. |
| `/MDBG` | MPU-401 diagnostics. Level 0 disables logging, 1 logs commands and reads, and 2 also logs data writes. |
| `/?` | Display the executable’s option list and accepted values. |

**Changing a running driver.** When you specify `/A`, `/I`, `/D`, `/H`, `/T` or `/P`, SBGEODE checks the space for the resulting `BLASTER` value in COMMAND.COM before submitting the request. Other changes leave the environment alone. The client retries a failed read once and sends the update only once.

| DOS `ERRORLEVEL` | Resident update |
| --- | --- |
| 0 | The client read back the settings and completed any requested environment update. |
| 1 | A local check failed, for example insufficient DOS environment space. The request was not submitted. |
| 2 | The update may have taken effect. Compare the reported settings with the `BLASTER` line in the output of `SET` before launching a game. Avoid automatically repeating `/R`. |
| 255 | The client could not prepare the request, read the initial settings, or obtain acceptance from the resident. |

If the resident accepted the request but both reads failed, the client uses the accepted values for `BLASTER` and returns 2. If the update status and current settings are both unknown, it leaves `BLASTER` unchanged. In DOS batch files, check `IF ERRORLEVEL` in descending order.

A resident `/NOVCPI` request that fails or cannot be confirmed also returns 2. Other accepted changes can remain in effect. Verify VCPI separately. The resident settings list omits this external Jemm state. At installation, watch for a warning if the requested VCPI change cannot be verified. The driver can still install.

</details>

## How SBGEODE differs from SBEMU

SBGEODE builds on crazii’s SBEMU. The upstream CS5535/CS5536 driver submission reports a successful DJGPP build and lists testing on physical hardware as pending. [Upstream test plan](https://github.com/crazii/SBEMU/pull/196)

We wrote the CS5536 AC’97 playback driver from scratch for SBGEODE, independently of SBEMU’s upstream CS5535/CS5536 driver and without using its code. SBGEODE 1.0 changed interrupt delivery, sample decoding and XMS buffer placement on the DOS side, as well as DMA scheduling and analog mixer control on the controller side. The results below come from a physical **500 MHz AMD Geode LX, CS5536 controller and Realtek ALC203 AC’97 codec** under MS-DOS 6.22. [SBEMU](https://github.com/crazii/SBEMU) · [Upstream CS5535/CS5536 driver](https://github.com/crazii/SBEMU/blob/43722f7318212dc50bac2df852ff16a3b3097067/mpxplay/au_cards/sc_cs5535.c)

| Area | What SBGEODE changes | Why it matters |
| --- | --- | --- |
| CS5536 playback | The controller can keep playing queued audio through a short CPU stall. The driver also handles a boundary condition when the hardware advances to the next playback buffer. | A brief interruption in CPU service need not become a gap at the speakers. Long stalls can still exhaust the queued audio. |
| Digital effects | The PCM mixer preserves sampling phase across blocks, offers eight-tap sinc interpolation, and holds the last DAC level when a transfer ends. Effects have their own volume control. | Short effects can end without an abrupt jump to zero. You can turn down effects while keeping FM music at the same level. |
| Sample playback compatibility | SBGEODE handles the SB16 DSP `42h` sample-rate command and preserves the decoder state between blocks of Creative ADPCM audio. | Software using `42h` can play samples at the intended pitch and tempo. Compressed effects can continue across block boundaries without restarting the decoder. |
| FM and General MIDI | FM can run at half or full synthesis rate. The SoundFont mixer uses a Geode-optimized voice loop and lets you set the share of CPU time spent rendering MIDI. | You can favor richer music or leave more processor time for the application. Dense arrangements can still lose notes. |
| DOS sound drivers | A protected-mode application's virtual sound interrupt can reach a resident real-mode handler. With Jemm, VCPI can be disabled after loading so compatible extenders use DPMI. | This covers software that runs in protected mode but relies on a real-mode sound driver, as well as extenders that otherwise bypass DPMI sound trapping. |
| Audio buffers in XMS | The optional `/XMSLOW` mode keeps new legacy XMS allocations entirely below the 16 MiB ISA DMA boundary. | Speech or effects streamed directly from XMS can play alongside FM music even when the machine has much more than 16 MiB of RAM. |

## Audio systems exercised on hardware

**1.0.6 on CS5536.** We compared 1.0.5 and 1.0.6 in 15 paired scenarios on a 500 MHz Geode LX. All 30 recordings were free of capture interruptions and clipping. Both versions reported 29 `EOP_ERR` events, with equal counts in each pair. The X-COM runs ended early in both versions. The period estimate cannot prevent gaps during long video mode changes.

Audio envelopes matched in 187 of 192 active 2-second windows after alignment. We required at least −65 dBFS in both recordings and a similarity score of at least 0.65. This comparison cannot verify every note.

In the 11 SoundFont pairs with GUGS, 1MGM and TIMGM6, the total number of note groups cut short fell from 5504 to 5419. This includes groups already fading out. Counts rose in some games, including Heretic. Neither version rejected a group. The highest ratio of peak interrupt time, including the game handler, to the last estimated period rose from 68.95% to 70.25% in these pairs.

**1.0.5 on CS5536.** We compared 1.0.4 and 1.0.5 in 17 paired game and player scenarios on a 500 MHz Geode LX. All 34 recordings were free of capture interruptions and clipping. Neither version reported a DMA pointer error or a rejected note group. Each reported 31 `EOP_ERR` events, with equal counts in each pair. A separate video mode test produced gaps of 116–124 ms in both versions.

Audio envelopes matched in 203 of 212 active windows. Each window was 2 seconds long. We required at least −65 dBFS in both recordings and a similarity score of at least 0.65. This comparison cannot verify every note.

In the 11 SoundFont comparisons, the highest measured interrupt load fell from 73.28% to 70.59% of the audio period. The total number of note groups cut short rose from 5335 to 5459. This count includes notes already fading out. In a separate diagnostic run of Descent II with GUGS, the lead voice of each of the 1841 affected groups was already in its release phase. Results vary with the game and bank.

**1.0.4 on CS5536.** We compared 1.0.3 and 1.0.4 in 30 paired game runs on a 500 MHz Geode LX. These included 20 main comparisons, 5 repeats in reverse order and 5 comparisons with other SoundFont banks. The 60 recordings showed no capture discontinuities or clipping. Neither version reported a DMA pointer error or a rejected note group. Both reported 57 `EOP_ERR` events in total, with equal counts in each pair. The cause of those events was not established in that comparison.

In the 12 main General MIDI comparisons with GUGS, the number of note groups released early fell from 2723 to 2528 overall. Results varied by game and bank. In a separate synthetic test with 49152 Note On events per version, the number of skipped OPL blocks with held keys fell from 335 to 0. The recording confirmed 4 melodic FM voices together with MIDI before and after the load. These results do not guarantee uninterrupted FM in more complex arrangements.

**CS5536 tests of the 1.0.3 executable.** On a 500 MHz Geode LX, `/SCL` reported the CS5536. All 75 PCM cycles passed without IRQ, DSP reset or allocation errors. At 38400 baud, the COM1 receiver captured all 6416 bytes in order, including 160 delayed final bytes of Note Off messages.

**Earlier CS5536 tests with a previous 1.0.3 build.** We compared 1.0.2 and 1.0.3 in 63 paired game and player scenarios on one 500 MHz Geode LX with CS5536. The 126 primary recordings had no capture discontinuities or clipping. Some passages differed between runs. Both versions showed occasional timing shifts in DOOM sound effects and brief audio interrupt overruns in Scream Tracker 3. A separate PCM test completed 828 cycles per version across 168 combinations without a missed interrupt target or a silent interval of 20 ms or longer inside the test signal. For applications that program DMA directly, keep each transfer within a single bank of 64 KiB on the low channels or 128 KiB on the high channels.

**Serial MIDI.** With the earlier 1.0.3 build at 38400 baud, the COM1 receiver captured all 92800 bytes in order, including 8192 delayed final bytes of Note Off messages. Audio interrupts continued while the UART was recovering. With no further MPU traffic, draining a full 4096-byte queue took about 24 seconds by polling estimate. The check covered the bytes at the receiver. Playback on a synthesizer and other UARTs requires separate testing.

**Playback checks for 1.0.2.** On the Geode LX, we recorded the candidate at 11,025, 44,100 and 48,000 Hz with all three filter settings, with and without MIDI load. Playback continued through the test passages on both stereo channels. We also verified IRQ 5, 7 and 9 in real and protected mode, digital effects alongside FM music, and XM playback after a pause. The 1.0.2 executable differs from its tested candidate by one byte in its version string.

**Earlier hardware results.** The following tables cover the 599,552-byte `SBGEODE.EXE` shipped in **1.0**, under MS-DOS 6.22 on the Geode LX / CS5536.

| Sound system or output path | Result with the 1.0 executable |
| --- | --- |
| DMX · Sound Blaster PCM with OPL music | Digital effects were audible at startup, after a level change, and after a normal return to DOS and relaunch on the same boot. |
| Real-mode Sound Blaster PCM | Individually triggered effects were identifiable in the analog recording. |
| Protected-mode digital audio | The recorded passages matched the reference audio. |
| XMS-backed digital effects | With `/XMSLOW`, the DMA address pointed to the original sample below 16 MiB and the effect was audible. |
| Miles · XMS-backed digitized speech | Speech played with the default XMS policy when the DMA address pointed to the original sample below 16 MiB. The voice was identified in the analog recording. |
| Creative ADPCM · block continuation | The recorded tone continued across the transition from the reference block to the continuation block. |
| Stereo PCM · channel routing | Left-only, right-only and two-channel passages played in sequence. The measured tones were 997 Hz and 1,499 Hz. |
| OPL timer registers | The timer flags observed by the DOS application matched the expected 80 µs and 320 µs intervals. |
| Sound Blaster DSP · sample transfer modes | The transfers produced identifiable tones. With `/FIXTC=0`, the measured frequencies matched the programmed rates. |
| Sound Blaster 16 · DSP rate command `42h` | Substituting `42h` for `41h` when setting the sample rate preserved the measured pitch with `/FIXTC=0`. |
| HMI OPL2 · default XMS and `/XMSLOW` | The recorded passages matched across both XMS settings. |

**Application playback on SBGEODE 1.0.** Each output listed below was selected in a DOS application and confirmed by comparing the Geode’s analog output with a reference recording.

| DOS sound system | Confirmed audio output |
| --- | --- |
| Miles | MPU-401 UART music rendered through a SoundFont bank |
| Tracker, S3M modules | Samples mixed to Sound Blaster PCM |
| Tracker, XM modules | Samples mixed to Sound Blaster PCM |
| WAV player | Sound Blaster 16 digital audio |
| SCI | FM synthesis |
| SCI | General MIDI rendered through a SoundFont bank |
| HMI Sound Operating System | OPL2 synthesis |
| HMI Sound Operating System | General MIDI rendered through a SoundFont bank |
| SCUMM | AdLib music |

## Compatibility and workarounds

| Symptom | Cause and action |
| --- | --- |
| FM cuts out during MIDI playback | While SoundFont voices are active, SBGEODE gives MIDI priority over software OPL. Select one music device in the application. Digital effects can play alongside either one. |
| MIDI notes sound late or end early | Large queues can delay events. The voice limit is a ceiling. The time budget can force the driver to release voices sooner. Try a simpler bank and check `/MSHARE` before increasing the limit. |
| A brief gap coincides with a video mode change | A long video BIOS call can outlast the 24 ms playback buffer. The driver cannot guarantee uninterrupted audio during a mode change. |
| An XM player crashes with an invalid opcode (exception 06) on an older driver | Update the driver and reboot. On the affected HDPMI32i layout, 1.0.2 protects a real-mode call interrupted by the sound card. The protection uses 96 bytes of DOS memory and requires no BIOS or memory manager patches. |
| Sample pitch is slightly high in a legacy Sound Blaster mode | The default time-constant correction rounds common sample rates. With `/FIXTC=0`, the driver follows the programmed divisor. Measured pitch error on high-speed commands 90h and 91h and on SB Pro stereo fell from about +1.4% to within 0.02% in the test tones. |
| A WAV player returns DOS code `74h` after playback | The analog output matched the expected WAV audio even though the player returned this code. |
| The CS5536 reports `EOP_ERR` during HMI OPL2 playback | The status flag appeared under both XMS policies. The recorded passages matched across settings, and the DMA pointer remained valid. |
| A real-mode program starts but has no sound | Its port accesses need a real-mode trap provider. With Jemm, load QPIEMU through JLOAD before starting SBGEODE and enable real-mode support. |
| A protected-mode application is silent while real-mode audio works | An extender that chooses VCPI can bypass HDPMI32i. If the extender also supports DPMI, load HDPMI32i and start the driver with `SBGEODE.EXE /T=6 /NOVCPI`. A VCPI-only extender cannot use that DPMI route. |
| Music plays but digitized speech or effects are missing or garbled | A program using a 24-bit DMA address can address the wrong memory when its XMS audio buffer extends above 16 MiB. Reboot and use `SBGEODE.EXE /XMSLOW` on first installation. |
| A legacy XMS allocation fails with error A0h | With `/XMSLOW`, the entire allocation must fit in a single block below 16 MiB. An 8 MiB request failed in this configuration and succeeded after a clean boot with the default policy. XMS 3.0 requests pass through to the manager. |
| An application stops before audio with `/XMSLOW` and reports only “insufficient memory” | Try the default XMS policy on a clean boot. One application reached its intro and generated 25 sound IRQs with the default policy, then stopped before the first sound IRQ with `/XMSLOW`. The largest free conventional block was 594,672 bytes in both cases. The application did not identify the allocation that failed. |
| An SCI application stops before FM playback and asks for more free memory | FM playback was confirmed on 1.0 under the normal configuration. With the largest free conventional block reduced to 594,704 bytes, the same application reported a shortfall of roughly 4 KiB under both XMS policies. Check the largest free block with `MEM /C` and free conventional memory before retrying. |


## Package and source

The DOS download includes `SBGEODE.EXE`, the ASCII quick start `SBGEODE.TXT`, the bilingual user guide `README.MD`, corresponding source and license notices. Use the accompanying `SHA256SUMS` to verify the ZIP. Inside the ZIP, `SHA256.TXT` verifies the individual files. The SHA-256 of `SBGEODE.EXE` in version 1.0.6 (420,352 bytes) is `a381eb7fa3aaaad83ee6fa940bc4909035952a547c2adc99e1abc33e51dde90c`.

On Linux, run `sha256sum -c SHA256SUMS` next to the downloaded ZIP, then run `sha256sum -c SHA256.TXT` in the extracted directory. Preserve file names and line endings.

To build it on Linux, extract `SOURCE.TAR` and enter `src/`, or open `src/` in the release checkout. With the DJGPP GCC 12.2.0 cross-toolchain and NASM 2.16.03 on your `PATH`, run `make -j8 VERSION=1.0.6`. The result is `output/sbemu.exe`, distributed as `SBGEODE.EXE`.

**Optional COM1 build.** The supplied executable checks readiness for each byte. Only after physically verifying that the transmitter accepts 16 bytes after THRE on the dedicated port at 3F8h, you can build with `make -j8 VERSION=1.0.6 COM1_FIFO16=1`. This enables bursts of up to 16 bytes under 8N1 with IER=00h and IIR=C1h. These registers alone cannot prove capacity. A smaller FIFO can lose bytes. Repeat the check after replacing hardware. Rebuild without the option for general use.

### Rebuilding and testing from Git

See [tests/README.md](https://github.com/OrdinaryLunatic/SBGEODE/blob/v1.0.6/tests/README.md) for the host arithmetic checks, incremental build test and DJGPP/Unicorn suite. The working tree can produce a different executable with the same version label. Record the SHA-256 of the file you test.

## Contributors

OrdinaryLunatic developed SBGEODE with assistance from Claude, ChatGPT and KIMI.

SBGEODE derives from crazii’s SBEMU, with shared audio code from MPXPlay, OPL emulation from DOSBox and SoundFont support derived from Cacodemon345’s work. Upstream also credits jiyunomegami for Linux driver ports and andersrodrig for the PC speaker implementation. The corresponding source retains the component licenses and copyright notices. [Project](https://github.com/OrdinaryLunatic/SBGEODE#sbgeode) · [License](COPYING) · [SBEMU](https://github.com/crazii/SBEMU) · [MPXPlay](https://mpxplay.sourceforge.net/) · [SoundFont implementation](https://github.com/Cacodemon345/VSBHDASF)

## Interesting facts

On January 2, 2027, **104 days** had passed since SBGEODE first played Sound Blaster audio on a physical Geode LX on September 20, 2026.

- **115 hours, 1 minute and 36 seconds** of recorded audio. Listening to the entire archive without a break would take more than four days.
- **4,134 unique recordings** from real hardware occupy **79.51 GB**.
- **4,110 timed hardware runs** took **117 hours and 15 minutes** in total.
- Testing for 1.0.6 added **149 timed runs** lasting **4 hours and 24 minutes** in total. The final comparison included **15 pairs** with **30 recordings**.

The figures cover the sessions completed through January 2, 2027. Identical PCM streams count once. Run time includes diagnostics and failed attempts. It overlaps with recording time and excludes development work.

## На русском

**SBGEODE — резидентный эмулятор Sound Blaster для DOS на системах Geode с CS5536 или с экспериментальной поддержкой CS5535.** Для проверки CS5535 использовалась модель. Воспроизведение на физическом CS5535 не проверялось. Когда игра программирует DSP Sound Blaster и канал ISA DMA, драйвер перехватывает запись в порты, читает сэмплы из буфера игры и вызывает виртуальное прерывание Sound Blaster на границе блока DSP. Записи в регистры OPL управляют FM-синтезатором. Микшер объединяет цифровой звук PCM, FM и, при включённом MIDI-синтезаторе, звук из банка SoundFont. Готовый поток поступает в обнаруженный контроллер Geode AC’97.

На Geode прерывание звукового контроллера может прийти, пока DOS переключает видеорежим. SBGEODE использует кольцевой DMA-буфер на четыре периода и по мере воспроизведения перемещает единственную метку конца периода. Благодаря запасу данных контроллер продолжает воспроизведение при краткой задержке обслуживания прерывания. Со стороны игры виртуальное звуковое прерывание может получить обработчик реального режима, даже если сама игра работает под 32-разрядным расширителем DOS.

Звук проверен на аналоговом выходе **AMD Geode LX 500 МГц с контроллером CS5536 и кодеком Realtek ALC203**. В записях подтверждены FM-музыка с цифровыми эффектами, речь из XMS, General MIDI через банки SoundFont и воспроизведение трекерных модулей через эмулируемый DSP. [Результаты по звуковым системам](#проверка-звуковых-систем-на-реальном-железе)

[Скачать SBGEODE 1.0.6 для DOS](https://github.com/OrdinaryLunatic/SBGEODE/releases/download/v1.0.6/SBGEODE-1.0.6.zip) · [Контрольная сумма ZIP](https://github.com/OrdinaryLunatic/SBGEODE/releases/download/v1.0.6/SHA256SUMS) · [English version](#sbgeode)

### Изменения в 1.0.6

**Голоса SoundFont.** Микшер теперь учитывает, в каком внутреннем блоке из 64 кадров завершается затухание голоса. Когда на все слои хватает времени, микшер может сохранить тихие атаки, которые раньше обрывались. Если из-за необычно короткого интервала между прерываниями оценка периода снизилась, она может постепенно восстановиться после стабилизации интервалов. Предел полифонии, `/MSHARE` и другие настройки по умолчанию не изменились. При высокой нагрузке ноты по-прежнему могут обрываться.

**Первые ноты MIDI.** В любой игре с SoundFont это возможно только при первом синтезе нот из очереди после включения синтезатора или замены банка. Если при 48 кГц первое заполнение буфера с нотами в очереди требует не менее 432 кадров и на синтез всего блока не хватит времени, SoundFont начинает звучать в последних 192–288 кадрах. Предшествующий звук PCM сохраняется. Это позволяет сохранить больше голосов ценой задержки первой атаки. При диагностическом повторе запоздалого заполнения из DOOM с TIMGM6 синтезатор сохранил 19 голосов из 19 вместо 4. В этом примере начальный участок из 312 кадров соответствует задержке на 6,5 мс. Задержка зависит от размера блока и доступного времени.

**Высота тона.** Команда Reset All Controllers (CC121) возвращает колесо высоты тона в центр на своём канале SoundFont. Команда Stop из очереди MPU делает это на всех каналах. Сброс исправляет высоту звучащих и последующих нот, сохраняя заданный диапазон изменения высоты тона и настройку строя.

### Изменения в 1.0.5

**SoundFont под нагрузкой.** При нулевом значении параметра синтезатор отводит на затухание голоса около 10 мс. Раньше микшер считал, что голос завершится за 64 внутренних кадра. Теперь после Note Off, All Sound Off (CC120) или новой ноты в той же исключающей группе он проверяет, сколько кадров действительно осталось. Это помогает микшеру уложиться в отведённое время.

**Выбор голосов.** Когда микшер решает, какие ноты сократить, он повторно использует рассчитанное при синтезе усиление только при совпадении с запрошенным уровнем. Предел голосов, `/MSHARE` и остальные настройки по умолчанию не изменились. В плотных пассажах ноты по-прежнему могут обрываться раньше времени.

### Изменения в 1.0.4

**XMS и DMA.** Ключи и значения по умолчанию сохранены. С `/XMSLOW` драйвер отклоняет адреса ниже 1 МиБ, полученные при фиксации блока XMS. Если освободить временный резерв не удалось, драйвер повторяет попытку один раз и при повторном отказе прекращает установку. При усечении игрой адреса DMA выше 16 МиБ старшие биты по-прежнему теряются. На 16-битных каналах DMA бит 16 теперь берётся из адреса слова. Если игра перезапускает одиночную передачу PCM в обработчике IRQ, новая передача может использовать остаток текущего звукового периода.

**SoundFont.** Микшер учитывает затраты на затухание до округления бюджета до целого числа голосов и учитывает стереоинтерполяцию один раз на кадр. После блока с нечётным числом кадров выдача одного готового кадра больше не вызывает досрочного снятия голосов. Микшер завершает интерполяцию последней ноты и после остановки голоса. Если нет полного MIDI-сообщения, при проверке активности пропускается сохранение x87.

**OPL вместе с MIDI.** В блоках до 288 кадров микшер может воспроизводить до 2 удерживаемых мелодических клавиш FM на процессоре от 350 МГц, если с начала прерывания прошло менее 2,4 мс. На процессоре от 450 МГц возможны 3 или 4 клавиши, если прошло менее 1,5 мс. Режим ритма, большее число клавиш или защита от перегрузки по-прежнему могут подавлять FM. Цифровые эффекты остаются доступны.

### Обновление с версии 1.0.5, 1.0.4, 1.0.3, 1.0.2 или 1.0.1

**Geode AC’97.** Сначала драйвер ищет проверенный на оборудовании CS5536 (PCI `1022:2093`). Только при его отсутствии он ищет CS5535 (PCI `100B:002E`). Оба контроллера используют один драйвер. Специальный ключ не нужен. Если подходящего контроллера нет или инициализация завершилась ошибкой, установка прекращается. Другие звуковые карты не поддерживаются. Программный OPL, SoundFont и последовательный вывод MIDI сохранены.

Замените `SBGEODE.EXE` и перезагрузите DOS перед загрузкой нового драйвера. Сохраните настройки Sound Blaster и `BLASTER`. Удалите ненулевые значения `/SCFM` и `/SCMPU`. Перед установкой проверьте контроллер ключом `/SCL`. Если меняете параметры резидентного драйвера из BAT-файла, перед запуском программы проверяйте [коды возврата](#ключи-командной-строки).

**SoundFont.** Синтезатор отбрасывает слишком длинные незавершённые сообщения SysEx, чтобы отправитель мог продолжить работу. Длинные данные SysEx по-прежнему не поддерживаются. При сокращении бюджета голосов синтезатор освобождает группы слоёв целиком. В плотных фрагментах ноты могут запаздывать или обрываться.

**Время и DMA.** Микшер исключает длинные паузы из оценки времени на синтез. При переключении видеорежима микропрограмма по-прежнему может прервать звук. Теперь PCM следует заданной частоте и вблизи 48000 Гц. Адрес эмулируемого DMA возвращается к началу своей страницы размером 64 или 128 КиБ. При отказе отображения памяти PCM выдаёт тишину, а команда идентификации DSP пропускает запись. По усечённому адресу DMA нельзя определить расположение буфера XMS выше 16 МиБ.

**Последовательный MIDI начиная с 1.0.3.** При записи в порты MPU драйвер сохраняет AL и ограничивает время опроса занятого UART. Неотправленные байты остаются в очереди на 4096 байтов в исходном порядке. Драйвер повторяет отправку при звуковых прерываниях и обращениях к MPU, включая команды и чтение данных. Поэтому последний байт Note Off может уйти и после прекращения записи игрой. Если обслуживание тоже прекратилось, байт останется ждать. Чтение FFh или открытый регистр делителя (DLAB) приостанавливает передачу. Дополнительный IRQ не нужен.

Выделите UART для SBGEODE и используйте совместимый приёмник на 38400 бод, 8N1. При отправке учитывайте бит занятости MPU (40h). Он устанавливается при наличии 2 байтов в очереди. Программа, игнорирующая этот бит, при переполнении может потерять данные, в том числе последний F7h сообщения SysEx. Потеря только тактового байта MIDI (F8h) не нарушает running status. Нота сможет завершиться, когда драйвер примет следующий байт данных. Если порт остаётся недоступен, программа может остановиться в ожидании готовности. Перед сменой порта MIDI восстановите соединение и дождитесь опустошения очереди. Смена занятого маршрута может быть отклонена. Не используйте этот же порт для мыши, консоли или отладчика.

Для последовательной отладки выделена отдельная очередь на 256 байтов. При переполнении часть журнала может потеряться. При выводе `/DBG` на последовательный порт `/MDBG=0` выбирает 9600 бод, а уровни 1 и 2 выбирают 115200 бод, в том числе после изменения настроек резидента. Открытый регистр делителя приостанавливает и отладочный вывод.

**Проверьте предел полифонии MIDI.** Версия 1.0.1 могла показывать 64 голоса при другом заданном значении, а синтезатор мог превышать указанный предел. Начиная с 1.0.2 ключи `/VMPU` и `/VMPU=1` задают 128 голосов. Для ограничения в 64 голоса укажите `/VMPU=64`. Драйвер соблюдает явно заданный предел от 32 до 256 голосов. По умолчанию MIDI-синтез выключен.

В [версии 1.0.2](https://github.com/OrdinaryLunatic/SBGEODE/releases/tag/v1.0.2) устранён сбой воспроизведения XM в некоторых сборках HDPMI32i, восстановлена работа IRQ 9, исправлены пауза, возобновление и обработка границ буферов DMA. Таймеры OPL правильно возвращают состояние через интерфейс QEMM в реальном режиме. При поступлении большой порции MIDI у обработчика остаётся время на микширование PCM.

### Требования и первый запуск

**Основная система для SBGEODE — MS-DOS 6.22.** Работа также подтверждена под FreeDOS и MS-DOS 7.1. При аппаратной проверке под MS-DOS 6.22 использовались JemmEx 5.87, QPIEMU и HDPMI32i.

| Режим приложения | Что требуется |
| --- | --- |
| Реальный режим DOS | Для перехвата обращений к портам нужен JemmEx или Jemm386 с загруженным QPIEMU либо совместимая версия QEMM. JemmEx предоставляет и XMS, и EMS. Для Jemm386 сначала загрузите отдельный менеджер XMS, например HIMEMX. |
| 32-разрядный защищённый режим DOS | Обращения к портам перехватывает HDPMI32i. Для этого расширитель DOS должен запускать приложение через DPMI. |
| Оба режима | Настройте загрузку менеджера памяти реального режима при старте DOS и загрузите HDPMI32i до SBGEODE. |

Загрузите JemmEx или Jemm386 через `CONFIG.SYS`. Распакуйте `SBGEODE.EXE` и убедитесь, что он, JLOAD и HDPMI32i доступны через `PATH`. Выполните следующие команды один раз после загрузки DOS из каталога с `QPIEMU.DLL` либо укажите JLOAD полный путь к DLL.

```dos
JLOAD.EXE QPIEMU.DLL
HDPMI32I.EXE -r -x
SET BLASTER=A220 I5 D1 H5 T6
SBGEODE.EXE /T=6
```

| Звуковой интерфейс | Настройки приложения и драйвера |
| --- | --- |
| Цифровые эффекты и речь | Выберите **Sound Blaster 16**, адрес **220h**, IRQ **5**, 8-битный DMA **1**, 16-битный DMA **5**. Если из подходящих устройств старая программа предлагает только **Sound Blaster Pro**, выберите его и запустите SBGEODE с `/T=4`. |
| FM-музыка | Выберите **AdLib** или **OPL** на порту **388h**. |
| General MIDI | Выберите **General MIDI / MPU-401** на порту **330h**. Подготовьте банк SoundFont 2 и запустите драйвер командой `SBGEODE.EXE /T=6 /VMPU=1 /VMSF=C:\MIDI\BANK.SF2` для синтеза с полифонией до 128 голосов. Без `/VMSF` драйвер ищет файл `SBEMUSF.SF2`. |

**Начните со штатных настроек XMS.** Речь и эффекты могут воспроизводиться напрямую из XMS, если буфер сэмпла целиком расположен ниже границы 16 МиБ. Если FM-музыка играет, а речь или эффекты пропадают либо искажаются, сначала проверьте выбранное в игре цифровое устройство, IRQ и DMA. Если параметры совпадают, перезагрузите DOS и при первом запуске драйвера выполните `SBGEODE.EXE /T=6 /XMSLOW`. Ключ меняет область, из которой старые XMS-клиенты могут выделять память. Одной программе это помогает, а другой может не хватить свободного блока ниже 16 МиБ.

Повторный запуск `SBGEODE.EXE` без параметров покажет действующие настройки резидентного драйвера. Для справки выполните `SBGEODE.EXE /?`.

Загрузить компоненты можно со страниц проектов. [Jemm и QPIEMU](https://github.com/Baron-von-Riedesel/Jemm) · [HDPMI32i](https://github.com/crazii/HX)

### Ключи командной строки

<details>
<summary>Настройки Sound Blaster, микшера, MIDI и совместимости</summary>

**Исходные значения до чтения `BLASTER`**

`/A=220 /I=5 /D=1 /H=5 /T=5 /P=330 /RM=1 /PM=1 /OPL=1 /FMQ=0 /VIRQ=1 /FIXTC=1`

`/VOL=100 /SFXVOL=100 /FILT=2 /SWAP=0 /K=22050 /O=1 /MSHARE=10 /VMPU=0 /VMSF=sbemusf.sf2`

`/MCOM=9 /DBG=0 /MDBG=0 /XMSLOW=0 /SC=0 /SCFM=0 /SCMPU=0`

Значения приведены для справки. При установке драйвер может взять A, I, D, H, T и P из `BLASTER`. Явно заданные ключи имеют приоритет. В примере первого запуска выбран `/T=6` для SB16. Разовые действия `/SCL`, `/COML` и `/R` выполняются только по запросу.

| Ключ | Назначение |
| --- | --- |
| `/A`, `/I`, `/D`, `/H` | Базовый адрес эмулируемой карты (220h или 240h), IRQ (5, 7 или 9), 8-битный DMA (0, 1 или 3) и 16-битный DMA (5, 6 или 7). Эти параметры также можно задать через `BLASTER`. |
| `/T` | Тип Sound Blaster. Значения 1–3 выбирают ранние модели SB, 4–5 — модели SB Pro, 6 — SB16. |
| `/RM`, `/PM` | Независимо включают и отключают поддержку реального и защищённого режимов. Например, `/RM=0` оставляет только защищённый режим. |
| `/NOVCPI` | Отключает VCPI в Jemm после загрузки драйвера. Полезен для расширителей DOS, которые при наличии обоих интерфейсов выбирают VCPI перед DPMI. Без этого ключа настройка Jemm сохраняется. Явный ключ `/NOVCPI=0` у резидента запрашивает включение VCPI. При первой установке 0 сохраняет текущее состояние VCPI. |
| `/XMSLOW` | Ограничивает новые выделения памяти через старые функции XMS блоками, целиком расположенными ниже 16 МиБ. По умолчанию выключен. Задаётся при первом запуске драйвера после загрузки DOS. |
| `/VOL`, `/SFXVOL` | Общая громкость и громкость цифровых эффектов, обе в диапазоне 0–100. Уменьшите `/SFXVOL`, чтобы приглушить эффекты, сохранив уровень FM-музыки. |
| `/OPL`, `/FMQ` | Первый ключ включает или отключает эмуляцию FM. Второй задаёт частоту синтеза. При 0 выбор автоматический (половинная частота ниже 450 МГц), при 1 частота половинная, при 2 полная. |
| `/K`, `/O` | Для совместимости с BAT-файлами драйвер принимает и показывает запрошенную частоту (`/K` от 4000 до 192000 Гц, по умолчанию 22050) и выход (`/O=0` или `1`, по умолчанию 1). На Geode частота выхода всегда 48 кГц, переключения разъёмов нет. Смена только этих параметров во время воспроизведения сохраняет работу карты и FM-синтезатора. |
| `/R` | Однократный перезапуск резидентного аудиодрайвера. Сначала остановите воспроизведение PCM. Если PCM занят, драйвер отклонит всю команду, даже если вместе с `/R` указаны `/K` или `/O`. |
| `/FILT`, `/SWAP` | Фильтрация PCM и порядок стереоканалов. На уровне 0 используется линейная интерполяция. На уровне 1 при входной частоте до 24 кГц включительно добавляется фильтр нижних частот. На уровне 2 применяется восьмиточечная sinc-интерполяция. Значение `/SWAP=1` меняет местами каналы PCM, `/SWAP=2` — каналы всего выходного сигнала. |
| `/FIXTC`, `/VIRQ` | Первый ключ корректирует постоянные времени DSP для распространённых частот дискретизации. Второй выбирает маршрут виртуального звукового прерывания. При `/VIRQ=1` программа защищённого режима может вызвать звуковой обработчик через вектор реального режима. При `/VIRQ=0` используется вектор защищённого режима. |
| `/P` | MPU-401 занимает два соседних порта, по умолчанию 330h и 331h. Выберите свободную пару с начальным адресом не выше FFFEh. Ключ `/P=0` отключает MPU-401. Драйвер проверяет оба порта на пересечение с SB, OPL, DMA, PIC и последовательными портами. В реальном режиме 388h зарезервирован даже при `/OPL=0`, поскольку QEMM обрабатывает чтение таймера по этому адресу. |
| `/MCOM`, `/DBG` | Значения 1–4 выбирают COM1–COM4. При задании адреса UART напрямую укажите кратное 8 значение от 100h до FFF8h, например `/MCOM=3F8`. Для MIDI и отладки нужны разные блоки из 8 портов. Номер COM и прямой адрес одного UART считаются конфликтом. По умолчанию `/MCOM=9` включает интерфейс MPU без вывода в последовательный порт. Последовательная мышь может занимать свой COM-порт, если вы не назначаете его SBGEODE. Значение `/DBG=0` выбирает консоль. При `/MCOM=0` для работы интерфейса MPU нужен программный синтез. Вывод MIDI через COM-порт несовместим с включённым `/VMPU`. В CS5536 нет встроенного MIDI-синтезатора. |
| `/VMPU` | При первой загрузке программный MIDI-синтез по умолчанию выключен. `/VMPU` и `/VMPU=1` включают его с пределом в 128 голосов. `/VMPU=0` выключает синтез. Предел можно задать явно в диапазоне 32–256. Например, `/VMPU=64` ограничивает полифонию 64 голосами. |
| `/VMSF` | Выбор банка SoundFont 2. Одна нота может занимать несколько голосов. Синтезатор резервирует память для 256 голосов, поэтому предел можно менять без повторной загрузки банка. |
| `/MSHARE` | Бюджет времени на MIDI-синтез составляет от 4 до 14 шестнадцатых долей периода воспроизведения (по умолчанию 10). При высокой нагрузке драйвер может прерывать ноты ещё до достижения предела полифонии. Меньший бюджет оставляет больше процессорного времени игре. |
| `/SCL`, `/SC`, `/SCFM`, `/SCMPU` | До установки `/SCL` выводит модель обнаруженного контроллера и закрывает устройство. Для CS5535 выводится `Geode CS5535 (experimental)`. Смотрите на текст ответа. Даже при успешном выводе списка код возврата равен 1. Укажите `/SC=0` для автоматического поиска или `/SC=1` для выбора первого совпадения. Индекс не задаёт модель контроллера. Удалите из командных файлов ненулевые значения `/SCFM` и `/SCMPU`. Эти ключи сохранены для совместимости и допускают только 0. |
| `/COML` | Выводит список доступных COM-портов. |
| `/MDBG` | Диагностика MPU-401. Уровень 0 отключает журнал, 1 регистрирует команды и операции чтения, 2 также регистрирует запись данных. |
| `/?` | Выводит список ключей и допустимых значений. |

**Изменение настроек резидента.** Если указаны `/A`, `/I`, `/D`, `/H`, `/T` или `/P`, SBGEODE до отправки запроса проверяет, хватит ли места в окружении COMMAND.COM для нового значения `BLASTER`. Остальные команды не меняют окружение. При сбое контрольного чтения клиент повторяет чтение один раз. Команда изменения отправляется только один раз.

| `ERRORLEVEL` в DOS | Результат изменения настроек |
| --- | --- |
| 0 | Клиент прочитал настройки резидента и при необходимости обновил окружение. |
| 1 | Команда не отправлена из-за ошибки локальной проверки, например нехватки места в окружении DOS. |
| 2 | Изменения могли вступить в силу. Перед запуском игры сверьте настройки резидента со строкой `BLASTER` в выводе команды `SET`. Избегайте автоматического повтора `/R`. |
| 255 | Клиент не смог подготовить команду, получить исходные настройки или получил отказ резидента. |

Если резидент принял команду, но оба контрольных чтения не удались, клиент записывает в `BLASTER` принятые значения и возвращает 2. Если неизвестны и результат записи, и текущие настройки, `BLASTER` остаётся прежним. В пакетных файлах DOS проверяйте `IF ERRORLEVEL` в порядке убывания кодов.

Если при настройке резидента запрос `/NOVCPI` завершился ошибкой или результат не подтверждён, клиент также возвращает 2. Остальные принятые изменения могут сохраниться. Проверьте VCPI отдельно. Список настроек резидента не показывает это внешнее состояние Jemm. При установке следите за предупреждением о неподтверждённом изменении VCPI. Драйвер при этом может установиться.

</details>

### Отличия SBGEODE от SBEMU

В основе SBGEODE лежит SBEMU от crazii. В описании драйвера CS5535/CS5536, предложенного для включения в SBEMU, подтверждена успешная сборка с DJGPP. Аппаратная проверка в плане испытаний отмечена как предстоящая. [План проверки драйвера SBEMU](https://github.com/crazii/SBEMU/pull/196)

Драйвер воспроизведения **CS5536 AC’97 написан для SBGEODE с нуля**, независимо от драйвера CS5535/CS5536 из SBEMU и без использования его кода. На стороне DOS в SBGEODE 1.0 изменены доставка звуковых прерываний, декодирование сэмплов и размещение буферов XMS. На стороне контроллера — организация передач DMA и управление аналоговым микшером. Результаты ниже получены под MS-DOS 6.22 на физическом **AMD Geode LX 500 МГц с контроллером CS5536 и кодеком Realtek ALC203 AC’97**. [SBEMU](https://github.com/crazii/SBEMU) · [Драйвер CS5535/CS5536 в SBEMU](https://github.com/crazii/SBEMU/blob/43722f7318212dc50bac2df852ff16a3b3097067/mpxplay/au_cards/sc_cs5535.c)

| Область | Что реализовано в SBGEODE | Как это сказывается на работе |
| --- | --- | --- |
| Воспроизведение через CS5536 | Контроллер продолжает читать подготовленные данные, пока процессор ненадолго занят. Драйвер учитывает граничный случай при переходе контроллера к следующему буферу. | Короткая задержка обслуживания может пройти без слышимого провала. При длительной задержке запас данных всё же исчерпывается. |
| Цифровые эффекты | PCM-микшер сохраняет фазу дискретизации при переходе между блоками, поддерживает восьмиотводную sinc-интерполяцию и удерживает последний уровень ЦАП после завершения передачи. Громкость эффектов регулируется отдельно. | Короткий эффект может закончиться без резкого скачка сигнала к нулю. Эффекты можно приглушить, сохранив громкость FM-музыки. |
| Совместимость при воспроизведении сэмплов | Драйвер обрабатывает команду DSP SB16 `42h` для задания частоты дискретизации и сохраняет состояние декодера между блоками Creative ADPCM. | Программы, использующие `42h`, могут воспроизводить сэмплы с заданной высотой тона и скоростью. Декодирование сжатого эффекта продолжается со следующего блока без перезапуска. |
| FM и General MIDI | FM-синтез работает на половинной или полной частоте. Цикл обработки голосов SoundFont оптимизирован для Geode. Долю процессорного времени, выделяемую MIDI, можно задать вручную. | Можно выбрать более насыщенное звучание или оставить больше времени приложению. В плотных аранжировках отдельные ноты всё ещё могут обрываться. |
| Звуковые драйверы DOS | Виртуальное звуковое прерывание программы защищённого режима может получить резидентный обработчик реального режима. В Jemm можно отключить VCPI после загрузки, чтобы совместимый расширитель выбрал DPMI. | Поддерживаются программы защищённого режима со звуковым драйвером реального режима, а также расширители, которые иначе обходили бы перехват звуковых портов через DPMI. |
| Звуковые буферы в XMS | Ключ `/XMSLOW` размещает новые блоки, запрошенные через старые функции XMS, целиком ниже 16 МиБ — границы адресации ISA DMA. | Речь и эффекты из XMS могут звучать одновременно с FM-музыкой, даже если в машине гораздо больше 16 МиБ памяти. |

### Проверка звуковых систем на реальном железе

**1.0.6 на CS5536.** На Geode LX 500 МГц мы сравнили 1.0.5 и 1.0.6 в 15 парных сценариях. Во всех 30 записях не было разрывов захвата и клиппинга. Обе версии зарегистрировали по 29 событий `EOP_ERR`, в каждой паре их число совпало. В обеих версиях прогоны X-COM завершились досрочно. Оценка периода не предотвращает провалы звука при долгой смене видеорежима.

После выравнивания огибающие звука совпали в 187 из 192 активных окон длительностью 2 секунды. Для совпадения требовались уровень не ниже −65 дБFS в обеих записях и коэффициент сходства не ниже 0,65. Такое сравнение не позволяет проверить каждую ноту.

В 11 парах с банками SoundFont GUGS, 1MGM и TIMGM6 общее число досрочно снятых групп нот снизилось с 5504 до 5419. Сюда входят и уже затухавшие группы. В отдельных играх, в том числе Heretic, число снятий выросло. Обе версии приняли все группы. В этих парах максимальное отношение пикового времени обработки прерывания с учётом обработчика игры к последней оценке периода выросло с 68,95% до 70,25%.

**1.0.5 на CS5536.** На Geode LX 500 МГц мы сравнили 1.0.4 и 1.0.5 в 17 парных сценариях с играми и проигрывателями. Во всех 34 записях не было разрывов захвата и клиппинга. Ни одна версия не зарегистрировала ошибок указателя DMA или отказов в приёме групп нот. Обе зарегистрировали по 31 событию `EOP_ERR`, в каждой паре их число совпало. При отдельной проверке смены видеорежима у обеих версий возникали провалы звука на 116–124 мс.

Огибающие сигнала совпали в 203 из 212 активных окон. Длительность каждого окна составляла 2 секунды. Порог уровня для обеих записей составлял −65 дБFS, порог сходства — 0,65. Такое сравнение не позволяет проверить каждую ноту.

В 11 сравнениях с SoundFont максимальная измеренная нагрузка обработчика прерывания снизилась с 73,28% до 70,59% звукового периода. Суммарное число досрочно снятых групп нот выросло с 5335 до 5459. Счётчик учитывает и уже затухающие ноты. В отдельном диагностическом запуске Descent II с банком GUGS головной голос каждой из 1841 затронутой группы уже находился в фазе затухания после отпускания. Результат зависит от игры и банка.

**1.0.4 на CS5536.** На Geode LX 500 МГц мы сравнили 1.0.3 и 1.0.4 в 30 парных игровых сценариях. Провели 20 основных сравнений, 5 повторов с обратным порядком запуска версий и 5 сравнений с другими банками SoundFont. В 60 записях не было разрывов захвата и клиппинга. В обеих версиях отсутствовали ошибки указателя DMA и отказы в приёме групп нот. Каждая версия зарегистрировала суммарно 57 событий `EOP_ERR`, в каждой паре их число совпало. Причину этих событий в том сравнении не установили.

В 12 основных сравнениях General MIDI с банком GUGS суммарное число досрочно снятых групп нот снизилось с 2723 до 2528. Результат зависел от игры и банка. В отдельном синтетическом тесте с 49152 событиями Note On на версию число пропущенных блоков OPL с удерживаемыми клавишами снизилось с 335 до 0. Запись подтвердила одновременное звучание 4 мелодических голосов FM и MIDI до и после нагрузки. В более сложных партиях прерывания FM по-прежнему возможны.

**Проверка EXE версии 1.0.3 на CS5536.** На Geode LX 500 МГц команда `/SCL` определила CS5536. Все 75 циклов PCM прошли без ошибок IRQ, сброса DSP и выделения памяти. На скорости 38400 бод приёмник COM1 получил все 6416 байтов по порядку, включая 160 задержанных последних байтов сообщений Note Off.

**Предыдущие испытания CS5536 с более ранней сборкой 1.0.3.** Мы сравнили 1.0.2 и 1.0.3 в 63 парных сценариях с играми и проигрывателями на одной системе Geode LX 500 МГц с CS5536. В 126 основных записях не было разрывов захвата и клиппинга. Некоторые фрагменты различались между запусками. В обеих версиях иногда наблюдались сдвиги времени воспроизведения эффектов DOOM и небольшие превышения периода звукового прерывания в Scream Tracker 3. В отдельном тесте PCM каждая версия прошла 828 циклов в 168 сочетаниях параметров. В каждом цикле получено требуемое число прерываний, внутри тестового сигнала не было пауз от 20 мс. Если программа напрямую настраивает DMA, буфер каждой передачи должен помещаться в один банк размером 64 КиБ на младших каналах или 128 КиБ на старших.

**Последовательный MIDI.** При проверке более ранней сборки 1.0.3 на скорости 38400 бод приёмник COM1 получил все 92800 байтов по порядку, включая 8192 задержанных последних байта сообщений Note Off. Во время восстановления UART звуковые прерывания продолжались. По оценке на основе опроса, без новых обращений к MPU на досылку полной очереди из 4096 байтов ушло около 24 секунд. Проверены байты на приёмнике. Воспроизведение на синтезаторе и работу других UART нужно проверять отдельно.

**Проверка воспроизведения для 1.0.2.** На Geode LX мы записали звук кандидата при 11 025, 44 100 и 48 000 Гц со всеми тремя настройками фильтра, с нагрузкой MIDI и без неё. На контрольных участках оба стереоканала звучали непрерывно. Также проверили IRQ 5, 7 и 9 в реальном и защищённом режимах, цифровые эффекты вместе с FM-музыкой и воспроизведение XM после паузы. Исполняемый файл 1.0.2 отличается от проверенного кандидата этой версии одним байтом в строке версии.

**Результаты предыдущих испытаний.** В таблицах ниже приведены измерения под MS-DOS 6.22 на Geode LX / CS5536 с файлом `SBGEODE.EXE` размером 599 552 байта из релиза **1.0**.

| Звуковая система или режим вывода | Результат с релизным файлом 1.0 |
| --- | --- |
| DMX · Sound Blaster PCM и OPL-музыка | Цифровые эффекты слышны при старте, после перехода на следующий уровень и при повторном запуске после штатного выхода в DOS без перезагрузки компьютера. |
| Sound Blaster PCM в реальном режиме | Каждый отдельно вызванный эффект удалось опознать в записи аналогового выхода. |
| Цифровой звук в защищённом режиме | Записанные фрагменты совпали с эталонной фонограммой. |
| Цифровые эффекты из XMS | С ключом `/XMSLOW` адрес DMA указывал на исходный сэмпл ниже 16 МиБ, и эффект был слышен. |
| Miles · оцифрованная речь из XMS | При штатных настройках XMS речь воспроизводилась, когда адрес DMA указывал на исходный сэмпл ниже 16 МиБ. Реплика опознана в записи аналогового выхода. |
| Creative ADPCM · продолжение блока | Записанный тон сохранялся при переходе от опорного блока к блоку продолжения. |
| Стерео PCM · распределение каналов | Последовательно прозвучали левый канал, правый канал и оба вместе. Измеренные частоты тонов — 997 и 1 499 Гц. |
| Регистры таймеров OPL | Флаги таймеров, которые читала DOS-программа, соответствовали ожидаемым интервалам 80 и 320 мкс. |
| Sound Blaster DSP · режимы передачи сэмплов | Тоны от передач удалось опознать в записи. С ключом `/FIXTC=0` измеренные частоты совпали с заданными. |
| Sound Blaster 16 · команда DSP `42h` | При замене команды `41h` на `42h` для задания частоты дискретизации измеренная высота тона с `/FIXTC=0` сохранилась. |
| HMI OPL2 · штатный режим XMS и `/XMSLOW` | Фрагменты записи совпали при обеих настройках XMS. |

**Воспроизведение в DOS-приложениях с SBGEODE 1.0.** Каждый из перечисленных режимов был выбран в самом приложении. Воспроизведение подтверждено сравнением записи аналогового выхода Geode с эталонной записью.

| Звуковая система DOS | Подтверждённый вывод |
| --- | --- |
| Miles | Музыка через MPU-401 UART с синтезом по банку SoundFont |
| Трекер, модули S3M | Сведение сэмплов с выводом через Sound Blaster PCM |
| Трекер, модули XM | Сведение сэмплов с выводом через Sound Blaster PCM |
| Проигрыватель WAV | Цифровой звук через Sound Blaster 16 |
| SCI | FM-синтез |
| SCI | General MIDI с синтезом по банку SoundFont |
| HMI Sound Operating System | Синтез OPL2 |
| HMI Sound Operating System | General MIDI с синтезом по банку SoundFont |
| SCUMM | Музыка AdLib |

### Совместимость и способы решения проблем

| Проявление | Причина и что можно сделать |
| --- | --- |
| FM прерывается во время воспроизведения MIDI | Пока активны голоса SoundFont, SBGEODE отдаёт им приоритет перед программным OPL. Выберите в приложении один источник музыки. Цифровые эффекты могут звучать с любым из них. |
| Ноты MIDI запаздывают или обрываются | При большой очереди события могут запаздывать. Если времени на синтез не хватает, драйвер снимает голоса ещё до достижения предела полифонии. Прежде чем повышать предел, попробуйте более простой банк и проверьте `/MSHARE`. |
| Короткий провал звука совпадает со сменой видеорежима | Вызов видео-BIOS может занять больше времени, чем покрывает буфер воспроизведения длительностью 24 мс. Во время переключения непрерывный звук не гарантирован. |
| На старом драйвере проигрыватель XM завершается с исключением 06 (недопустимый код операции) | Обновите драйвер и перезагрузите DOS. В затронутых сборках HDPMI32i версия 1.0.2 сохраняет адрес вызова процедуры реального режима при прерывании от звукового контроллера. Для защиты требуется 96 байт памяти DOS. Менять BIOS или менеджер памяти не нужно. |
| В старом режиме Sound Blaster сэмпл звучит чуть выше положенного | В штатном режиме коррекция постоянной времени округляет распространённые частоты дискретизации. С `/FIXTC=0` драйвер использует запрограммированный делитель. Для команд высокоскоростного режима 90h и 91h и стереорежима SB Pro отклонение высоты тестового тона уменьшилось примерно с +1,4 % до 0,02 % или меньше. |
| Проигрыватель WAV после воспроизведения возвращает в DOS код `74h` | При таком коде возврата запись аналогового выхода совпала с ожидаемым звуком WAV. |
| При воспроизведении HMI OPL2 контроллер CS5536 выставляет `EOP_ERR` | Флаг появлялся при обеих настройках XMS. Записанные фрагменты совпали, указатель DMA оставался корректным. |
| Программа реального режима запускается без звука | Нужен перехват её обращений к портам. Если используется Jemm, загрузите QPIEMU через JLOAD до запуска SBGEODE и включите поддержку реального режима. |
| Звук есть в реальном режиме, а программа защищённого режима молчит | Расширитель DOS может выбрать VCPI и обойти HDPMI32i. Если расширитель поддерживает DPMI, загрузите HDPMI32i и запустите `SBGEODE.EXE /T=6 /NOVCPI`. Для расширителя, поддерживающего только VCPI, этот способ недоступен. |
| Музыка играет, но оцифрованная речь или эффекты пропадают либо искажаются | Если звуковой буфер XMS выходит за границу 16 МиБ, 24-битный адрес DMA может указывать на другую область памяти. Перезагрузите DOS и при первой установке драйвера выполните `SBGEODE.EXE /XMSLOW`. |
| Старая функция выделения XMS возвращает ошибку A0h | При `/XMSLOW` весь запрошенный объём должен помещаться в один блок ниже 16 МиБ. Запрос на 8 МиБ в этой конфигурации завершился отказом, а после чистой загрузки со штатными настройками — успешно. Запросы XMS 3.0 передаются менеджеру памяти напрямую. |
| С `/XMSLOW` приложение до начала воспроизведения сообщает только «insufficient memory» | Попробуйте штатные настройки XMS после чистой загрузки. При них одно приложение дошло до вступления и сгенерировало 25 звуковых прерываний. С `/XMSLOW` оно остановилось до первого прерывания. В обоих случаях крупнейший свободный блок обычной памяти составлял 594 672 байта. Приложение не указало, какой запрос памяти завершился отказом. |
| Приложение SCI останавливается до начала FM-музыки и просит освободить память | В штатной конфигурации воспроизведение FM подтверждено на версии 1.0. Когда крупнейший свободный блок обычной памяти уменьшили до 594 704 байт, приложение сообщило о нехватке примерно 4 КиБ при обеих настройках XMS. Проверьте размер крупнейшего свободного блока командой `MEM /C` и освободите обычную память перед повторным запуском. |

### Комплект поставки и исходный код

В архиве для DOS находятся `SBGEODE.EXE`, краткая инструкция `SBGEODE.TXT` в ASCII, двуязычное руководство `README.MD`, соответствующие исходники и тексты лицензий. Приложенный файл `SHA256SUMS` позволяет проверить ZIP целиком, а `SHA256.TXT` внутри архива — каждый файл по отдельности. SHA-256 файла `SBGEODE.EXE` из версии 1.0.6 (420 352 байт) — `a381eb7fa3aaaad83ee6fa940bc4909035952a547c2adc99e1abc33e51dde90c`.

В Linux выполните `sha256sum -c SHA256SUMS` рядом со скачанным ZIP, затем `sha256sum -c SHA256.TXT` в каталоге распаковки. Сохраните имена файлов и окончания строк.

Для сборки под Linux распакуйте `SOURCE.TAR` и перейдите в `src/` либо откройте `src/` в рабочей копии релиза. Добавьте кросс-компилятор DJGPP GCC 12.2.0 и NASM 2.16.03 в `PATH` и выполните `make -j8 VERSION=1.0.6`. Результат сборки — `output/sbemu.exe`, в релизе он называется `SBGEODE.EXE`.

**Отдельная сборка для COM1.** Готовый исполняемый файл проверяет готовность перед каждым байтом. Только после физической проверки, что передатчик выделенного порта 3F8h принимает 16 байтов после THRE, можно собрать драйвер командой `make -j8 VERSION=1.0.6 COM1_FIFO16=1`. В режиме 8N1 при IER=00h и IIR=C1h разрешается передача до 16 байтов за раз. Одни только значения регистров не подтверждают вместимость. При меньшем FIFO возможна потеря байтов. После замены оборудования повторите проверку. Для обычного использования пересоберите без этого параметра.

#### Сборка и проверка из Git

В [tests/README.md](https://github.com/OrdinaryLunatic/SBGEODE/blob/v1.0.6/tests/README.md#на-русском) описаны проверки арифметики, зависимостей сборки и тесты DJGPP в Unicorn. Локальная сборка может отличаться от опубликованной при той же строке версии. Записывайте SHA-256 проверяемого файла.

### Участники проекта

OrdinaryLunatic разработал SBGEODE при участии Claude, ChatGPT и KIMI.

В основе проекта — SBEMU от crazii, общий код обработки звука из MPXPlay, эмуляция OPL из DOSBox и поддержка SoundFont на основе работы Cacodemon345. В SBEMU также отмечен вклад jiyunomegami в перенос драйверов из Linux и andersrodrig в реализацию PC Speaker. В исходниках сохранены лицензии компонентов и уведомления об авторских правах. [Проект](https://github.com/OrdinaryLunatic/SBGEODE#на-русском) · [Лицензия](COPYING) · [SBEMU](https://github.com/crazii/SBEMU) · [MPXPlay](https://mpxplay.sourceforge.net/) · [Реализация SoundFont](https://github.com/Cacodemon345/VSBHDASF)

### Интересные факты

2 января 2027 года исполнилось **104 дня** с момента, когда SBGEODE впервые воспроизвёл звук Sound Blaster на физическом Geode LX. Это произошло 20 сентября 2026 года.

- **115 часов 1 минута 36 секунд** записанного звука. На прослушивание всего архива без перерыва ушло бы больше четырёх суток.
- **4 134 уникальные записи** с реального оборудования занимают **79,51 ГБ**.
- За **4 110 прогонов с замером времени** на реальном оборудовании набралось **117 часов 15 минут**.
- При проверке 1.0.6 добавилось **149 прогонов с замером времени** общей длительностью **4 часа 24 минуты**. Итоговое сравнение включало **15 пар** с **30 записями**.

Статистика охватывает испытания, завершённые по 2 января 2027 года включительно. Одинаковые потоки PCM учитывались один раз. В общее время прогонов включены диагностические запуски и неудачные попытки. Время прогонов частично совпадает с длительностью записей и не включает работу над кодом.
