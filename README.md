# nutgraph

nutgraph graphs the readings of one or more UPSes live, in a window: watts, volt-amperes, load, voltages, battery charge, runtime, temperatures, anything numeric the UPS reports. It reads them from [Network UPS Tools](https://networkupstools.org/) (NUT), so it works with every UPS that NUT supports, from any vendor, on the local machine or on other hosts, side by side.

![nutgraph with four UPSes over six hours: each title line gives the status, voltage, load and runtime, and the power and its cost; one UPS is on battery in red, another is charging, and the bold line on top adds them all up](screenshot.png)

## Features

- Several UPSes at once, each with a graph of its own, and one panel per unit inside it (W and VA together, then %, V, A, Hz, temperature in °F, times in minutes).
- The same color for the same variable in every UPS's graph.
- Each UPS read as often as its driver refreshes its values, learned in its first ten minutes (12 or 30 seconds for most USB drivers), or every 1 to 3600 seconds for all; shown over 5 minutes up to the history kept (a day, or up to a week with `-k`); both can be changed in the window, the range also with the mouse wheel over the graphs.
- A history file per UPS and day (CSV, in `~/.local/share/nutgraph/`), read back in at start: the graphs go on across restarts, and an outage keeps the time it began. The files also open in a spreadsheet or gnuplot.
- A sidebar with each UPS and its variables in sections by category (battery, input, output, ups...), each opened with a click; tick a variable to graph it. Every reading fetches all of a UPS's numeric variables, so a variable ticked later shows its history from the start.
- The legend shows the latest values, or the values under the pointer.
- One nutgraph per desktop session: starting it again, from the menu say, brings the running window to the front.
- Where each UPS is, after its name in the sidebar: `location=` in its `[ups ...]` section, or else `device.location` from its NUT host (`override.device.location` in `ups.conf`).
- `total=false` in a UPS's `[ups ...]` section leaves it out of the totals in the bold line above the graphs (its window and its 30 days), for a load already counted in another: a machine whose BMC reports its power, plugged into a metered PDU that is in the list too.  Its own graph and figures stay, and the sidebar says "not in total" after its name.
- `critical=false` in a UPS's section makes it no alarm: when it stops answering (a lab machine whose outlets are off at night), its name stays as it is and "not answering since" shows in dim red, without blinking.
- Each graph's title shows the UPS's average power over the Range and, with `cost=` (per kWh) in the config, what it costs per day and month; `overhead=` adds the UPS's own losses (a power meter at its plug against `ups.realpower` gives the factor), globally or per UPS in its `[ups ...]` section.  `idle=` (per UPS, in W) adds what the UPS itself draws regardless of the load, measured at its plug with nothing plugged into it.  nutgraph also graphs that power at the wall as its own variable, `wall.realpower` (section "wall").  A UPS that says 0 W but some VA (a load too small for its watt meter) counts its VA times `pf=` (per UPS, default 0.5), marked as an estimate.  Without it, nutgraph takes the model's value from `ups-idle.csv`, a small table of verified values (ENERGY STAR listings checked against the model NUT reports, and measurements); additions welcome. A `ups-idle.csv` next to the program comes first, so `./nutgraph` in the build directory uses the repo's copy without installing.
- A running total of the last 30 days under each UPS in the sidebar (kWh, and the cost with `cost=` set, plus how much of the 30 days was measured), from a small per-day energy log kept for good.  With two or more UPSes, a bold line above the graphs adds them all up: "avg 1h = ..." for the time window shown, and on its left "total 30d = ..." for the 30 days, room permitting.
- A click on the triangle before a UPS's name in the graphs (or on the name) folds its graph away and keeps its title line with power and cost; with all folded, the window is a compact cost list.
- Each title line shows the UPS's status, battery charge while on battery or charging, voltage, load and runtime between its name and its power: dim while online, red and blinking while on battery, low, shutting down or overloaded.
- The config can be edited by hand while nutgraph runs: it takes over the hand-set values before saving and keeps comments.
- Dark graphs with a dark GTK theme, or set with `theme=dark` (or `light`) in the config.
- Styles: lines from reading to reading (with a dot on each reading once they are far enough apart), steps that hold each reading until the next, or dots alone, nothing claimed between readings; Auto, the default, shows dots while the readings are a pixel or more apart and steps once they crowd closer.
- The settings are in `~/.config/nutgraph/nutgraph.conf`, which only you write; nutgraph takes a change to it over while it runs. What nutgraph remembers itself (the UPSes from the last run, the variables ticked, the open sections, the interval, the time window, the style, and the window's size and position) is in `~/.local/state/nutgraph/state`, written a second after each change and at the end, and comes back at the next start. An older nutgraph kept all of it in `nutgraph.conf`; the first start moves its own state out, keeping the old file as `nutgraph.conf.pre-state`.
- It talks NUT's network protocol to `upsd` directly, with a reader thread per UPS: no `upsc` processes.
- A UPS that stops answering turns red, "not answering since" its last good reading (not "down": the UPS itself may be fine), its lines break at the gap and its legend shows "-"; it is asked again every interval and picks up by itself when it's back.
- Outages show as bands behind the lines: light red where a UPS didn't answer, hatched grey where nutgraph wasn't running. Hovering over one tells which it was, from when to when and how long.
- The graph's title shows each UPS's maker and model. If another device starts answering under a UPS's name (cables switched, a UPS replaced), the lines break and a dashed line marks the change.

## Requirements

- GTK 3 and `pkg-config`: `pkg install gtk3 pkgconf` on FreeBSD, `dnf install gtk3-devel` on Fedora
- A NUT `upsd` to read from; reading needs no login. For a UPS on another host, its `upsd` has to listen on an address you can reach (`LISTEN` in `upsd.conf`).

## Building

    make
    make install

`make install` puts the program in `/usr/local/bin`, the man page in `/usr/local/share/man/man1` and a desktop entry in `/usr/local/share/applications`; set `PREFIX` (and `DESTDIR` for staging) to change that. The Makefile works with BSD make and GNU make 4.0 or later. Written on FreeBSD (clang) and tested on Fedora 44 (gcc); it should build anywhere GTK 3 does.

## Usage

    nutgraph [-i secs] [-k days] [-v var[,var...]] [-w mins] [ups[@host[:port]] ...]

For example, the local UPS `eaton5s` and the UPS `cp1500` on host `gw`, every 5 seconds:

    nutgraph -i 5 eaton5s cp1500@gw

After that, plain `nutgraph` brings the same view back. With no UPS given the first time, it graphs every UPS that `upsd` on localhost knows. See `nutgraph(1)` for the details.

## License

BSD 2-Clause; see [LICENSE](LICENSE).
