# Wifi channels scanning

Wi-Fi Channel Scan is a ground-station diagnostic mode for finding busy or quiet Wi-Fi channels.

When enabled, the GS puts the USB Wi-Fi adapter into monitor mode and continuously hops through the channels allowed by the selected Wi-Fi band:

- 2.4 GHz: channels 1-13
- 5.8 GHz: channels 36-165

![First sweep over both bands on the Oculus Go](/doc/images/wifi_channels_scan.gif "First sweep over both bands, three times faster than real")

The first sweep fills the charts, then the quietest channels appear at the bottom.

![alt text](/doc/images/wifi_schannels_scan.jpg  "wifi_schannels_scan.jpg")

Each band has its own bar chart:

- The height of a bar is the part of the time the channel is busy with Wi-Fi traffic. The scale is not linear, so weak traffic stays visible.
- The color shows the same: teal is below 10%, orange 10-30%, red above 30%.
- The thin line above a bar is its recent peak.
- The yellow column is the channel being listened to now.

The line at the bottom lists the three quietest channels of each band, best first. They are marked in the charts too. The list appears after the first sweep and looks back on the last 10 sweeps, so a neighbour who transmits only now and then still counts. Traffic on neighbouring channels is taken into account.

One sweep takes about 8 seconds in 2.4 GHz and 23 seconds in both bands (RTL8812AU on Oculus Go).

Without a working adapter the bottom line shows the reason, and nothing is measured.

Only Wi-Fi packets are counted. Other interference, such as analog video transmitters, is not visible here; the [Spectrum](/doc/spectrum.md) mode shows it.

This mode does not connect to the air unit and does not automatically change the configured air/GS link channel. It is only a measurement view to help the user manually choose a better Wi-Fi channel.
