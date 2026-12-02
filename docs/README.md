# docs

- [AUDIT.md](AUDIT.md): Week 1 code audit, the problems found and how they were fixed.
- [DATA_PROTOCOL.md](DATA_PROTOCOL.md): real-data collection protocol (mounting, fault setups, variations, multi-day split).

Put block diagrams, wiring photos, benchmark tables and design notes here.

## Design decisions (worth explaining in interviews)

- **esp_timer instead of vTaskDelayUntil.** vTaskDelayUntil is limited to the 1 ms
  tick, so tick slip becomes sampling jitter. The hardware timer only notifies the
  task, which keeps the I2C read out of timer context.
- **Overrun detection via the notification count.** A count above 1 means missed
  slots. The sequence number skips ahead, so the loss is visible all the way to the CSV.
- **Gap-free windows.** A window with a missing sample is not a uniform time
  series and would corrupt the FFT, so it is discarded and counted, never patched.
- **Raw counts plus CRC32 on the wire.** No resolution loss, and the PC can prove each
  window arrived intact.
- **Mock sensor modelled on vibration physics.** Imbalance shows as 1X radial,
  looseness as harmonics, a sub-harmonic and impacts. The pipeline and features can
  be developed before the hardware exists, and mock data is always tagged and never
  mixed with real data.
- **Sensor recovery in the sampler.** A loose jumper costs about 1 s of data, not
  the whole recording session.
- **UART driver for the console.** Printing a 5 KB line no longer busy-waits the CPU,
  and a low-priority `console` task on core 0 (prio 2) accepts `label`, `status`,
  and `help` commands at runtime while discarding any partial window on label switch.
- **MPU6050 DLPF at 184 Hz.** Anti-aliasing for 1 kHz sampling (Nyquist 500 Hz).
