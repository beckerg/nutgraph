# nutgraph

nutgraph graphs the readings of one or more UPSes live, in a window. It shows anything numeric a UPS reports: watts, volt-amperes, load, voltages, battery charge, runtime and temperatures.

It reads the UPSes through [Network UPS Tools](https://networkupstools.org/) (NUT). So it works with every UPS that NUT supports, from any vendor, and it can show UPSes on the local machine and on other hosts side by side.

![nutgraph with four UPSes over six hours: each title line gives the status, voltage, load and runtime, and the power and its cost. One UPS is on battery, in red, and another is charging. The bold line on top shows their sum](screenshot.png)

## The graphs

- Each UPS gets a graph of its own, with one panel per unit: W and VA together, then %, V, A, Hz, temperatures in °F, times in minutes, and round-trip times in ms. The ms panel's range holds 98% of the readings, so a spike or two, like a host still busy booting, doesn't squash the rest. A spike above it is pinned to the top, with a small triangle over it.
- A variable has the same color in every UPS's graph.
- The legend shows the latest values. With the pointer over a graph, it shows the values at that time instead, and a line marks the time.
- The time axis shows the start of the time window at its left end and now at its right, with round times in between. It sits right under the last graph shown.
- Each graph's title line shows the UPS's status, voltage, load and runtime, then its average power and what it costs. A device that reports round trips instead, such as nutbridge's ping and dns types, shows its average and slowest round trip over the time window and its loss there. The status is dim while the UPS is online. It turns red and blinks while the UPS is on battery, low, shutting down or overloaded.
- A click on the triangle before a UPS's name folds its graph away. The title line stays, with its power and cost. With every graph folded, the window becomes a compact cost list.
- A UPS that stops answering shows "not answering since" the time of its last good reading. Its lines break at the gap. nutgraph keeps asking, every 2 seconds for the first 3 minutes and then at least every 10 seconds, and the UPS comes back by itself. When upsd stops, nutgraph notices at once, and the outage then shows from that very moment. The other UPSes on that host are read at once as well.
- Outages show as bands behind the lines: light red where a UPS didn't answer, and hatched grey where nutgraph wasn't running. With the pointer over a band, a box tells which it was, from when to when, and for how long.
- If another device starts answering under a UPS's name (cables switched, or a UPS replaced), the lines break and a dashed line marks the change.
- Four styles: lines from reading to reading, steps that hold each reading until the next, dots alone, or Auto (the default). Auto shows dots while the readings are at least a pixel apart, and steps once they crowd closer.
- The graphs follow the GTK theme: dark with a dark theme, and light with a light one. `theme=dark` or `theme=light` in the settings overrides that.

## Power and cost

- The average power of each UPS is at the wall. nutgraph uses `input.realpower` where the UPS reports it. Otherwise it takes `ups.realpower` (the UPS's output), times `overhead=` for the UPS's own losses, plus `idle_watts=` for what the UPS draws with no load.
- Without `idle_watts=`, nutgraph looks the UPS's model up in `ups-idle.csv`. That's a small table of verified values: ENERGY STAR listings checked against the model NUT reports, and measurements. Additions are welcome. A copy next to the program comes first, so a `./nutgraph` in the build directory uses the repo's copy without installing.
- A UPS whose watt meter reads 0 W on a small load counts its VA times `power_factor=` (default 0.5) instead. Such figures are marked as estimates, with ≈ in place of =.
- The power at the wall is also a variable of its own, `wall.realpower`, in the section "wall".
- With `kwh_price=`, each title line also shows the cost per day and per month.
- Under each UPS, the sidebar shows its last 30 days: energy, cost, and how much of the 30 days was measured. They come from a small per-day energy log that nutgraph keeps for good. The tooltip says the same in words.
- With two or more UPSes, a bold line above the graphs shows their sum. On its left is the total of the last 30 days, and on its right the average over the time window shown. Each half has a tooltip with a table by UPS.
- `counted_in=pdu1` leaves a UPS out of the totals, because its power is counted already in pdu1's. That's for a machine whose BMC reports its power while it hangs on a metered PDU that is in the list too. Its own graph and figures stay, and the sidebar says "counted in pdu1" after its name.

## The sidebar

- At the top are the Interval, the Range and the Style.
- The Interval is how often each UPS is read. In auto, the default, nutgraph learns each UPS's pace in its first ten minutes: as often as its driver refreshes its values, which is every 12 or 30 seconds for most USB drivers. A fixed interval of 1 to 3600 seconds applies to all UPSes.
- The Range is the time window shown, from 5 minutes up to the history kept: a day, or up to a week with `history_days=` or `-k`. The mouse wheel over the graphs changes it too.
- Below them comes each UPS, with its location after its name and its variables in sections by category, such as battery, input, output and ups. A click opens a section, and a tick graphs a variable. Every reading fetches all of a UPS's numeric variables, so a variable ticked later shows its history from the start.

## Settings

The settings are in `~/.config/nutgraph/nutgraph.conf`. Only you write this file. nutgraph reads it at the start, and it notices a change while it runs. Most changes take effect at once. A new UPS list, theme, arrows or history_days takes effect at the next start. The older names of the settings (keep, cost, bands, axis, idle, pf, total, critical) still work.

In the `[nutgraph]` section:

| key | meaning | default |
|---|---|---|
| `ups` | the UPSes, separated by semicolons | those from the last run |
| `history_days` | days of history kept, 1 to 7 | 1 |
| `kwh_price` | the price of a kWh | none |
| `currency` | shown before a cost | `$` |
| `overhead` | the wall's power over the UPS's output, 1 to 2 | 1 |
| `band_height` | how much of a graph's height the outage bands fill, in percent | 85 |
| `theme` | `auto`, `light` or `dark` | `auto` |
| `time_axis` | `graphs` (under the last graph shown) or `bottom` (at the bottom of the window) | `graphs` |
| `arrows` | `cached` (the sidebar's arrows from the icon theme, looked up once) or `theme` (as GTK draws them) | `cached` |

In a UPS's own section, such as `[ups eaton5s]`:

| key | meaning |
|---|---|
| `location` | where it is, shown after its name (otherwise its NUT host's `device.location`) |
| `overhead` | its own overhead, in place of the global one |
| `idle_watts` | what it draws with no load, in W |
| `power_factor` | the power factor for its VA when its watt meter reads 0 (default 0.5) |
| `counted_in` | the device that counts its power already, such as a PDU: leaves it out of the totals |
| `alarm=false` | no alarm when it stops answering (for a lab machine whose outlets are off at night): "not answering since" shows in dim red, without blinking |

## What nutgraph keeps

- `~/.local/state/nutgraph/state` holds what nutgraph remembers itself. That's the UPSes from the last run, the variables ticked, the sections open, the interval, the time window, the style, and the window's size and position. nutgraph writes it a second after each change and when it ends, so a crash loses at most the last second.
- `~/.local/share/nutgraph/UPS/` holds a history file for each day (CSV) and the energy log (`energy.csv`). nutgraph reads the history back in at the start, so the graphs continue across restarts, and an outage keeps the time it began. The files also open in a spreadsheet or gnuplot.
- An older nutgraph kept its state in `nutgraph.conf`. The first start of a newer one moves the state out, and keeps the old file as `nutgraph.conf.pre-state`.

## How it runs

- It talks NUT's network protocol to `upsd` directly, with one reader thread per UPS, and starts no `upsc` processes.
- It wakes up only when there is something to do: for a reading, when the time axis has moved by a pixel, or for a blink. With six UPSes that comes to about five wake-ups a second.
- There is one nutgraph per desktop session. Starting it again, from the menu for example, brings the running window to the front.

## Requirements

- GTK 3 and `pkg-config`: `pkg install gtk3 pkgconf` on FreeBSD, or `dnf install gtk3-devel` on Fedora.
- A NUT `upsd` that nutgraph can reach. Reading needs no login. For a UPS on another host, its `upsd` has to listen on an address you can reach (`LISTEN` in `upsd.conf`).

## Building

    make
    make install

`make install` puts the program in `/usr/local/bin`, the man page in `/usr/local/share/man/man1`, `ups-idle.csv` in `/usr/local/share/nutgraph` and a desktop entry in `/usr/local/share/applications`. Set `PREFIX` to install elsewhere, and `DESTDIR` for staging. The Makefile works with BSD make and with GNU make 4.0 or later. nutgraph is written on FreeBSD (clang) and tested on Fedora 44 (gcc). It should build anywhere GTK 3 does.

## Usage

    nutgraph [-i secs] [-k days] [-o var[,var...]] [-v] [-w mins] [ups[@host[:port]] ...]

For example, the local UPS `eaton5s` and the UPS `cp1500` on the host `gw`, every 5 seconds:

    nutgraph -i 5 eaton5s cp1500@gw

After that, a plain `nutgraph` brings back the same view. Started the first time without a UPS, it graphs every UPS that `upsd` on localhost knows.

`-o` sets the variables ticked at the start. `-v` shows how nutgraph is doing at the bottom of the window, and `-vv` and `-vvv` also log what it does to stderr. See `nutgraph(1)` for the details.

## License

BSD 2-Clause. See [LICENSE](LICENSE).
