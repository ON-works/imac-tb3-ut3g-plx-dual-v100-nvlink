-- Permanent WirePlumber 0.4.x audio tuning for Apple iMac18,3 (Intel PCH 00:1f.3 + Cirrus CS8409/CS42L83).
-- Fixes 48kHz -> 44.1kHz rate mismatch, CS8409 LPIB XRUN storms, and idle suspend pops.
rule = {
  matches = {
    {
      { "node.name", "equals", "alsa_output.pci-0000_00_1f.3.analog-stereo" },
    },
  },
  apply_properties = {
    ["audio.rate"] = 48000,
    ["api.alsa.period-size"] = 1024,
    ["api.alsa.period-num"] = 3,
    ["api.alsa.headroom"] = 1024,
    ["session.suspend-timeout-seconds"] = 0,
  },
}

table.insert(alsa_monitor.rules, rule)
