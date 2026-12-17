#!/usr/bin/env python3
"""Verify SdStatusBar telemetry parsing, bar-level mapping, and RAT formatting."""
import argparse
import os
import subprocess
import tempfile
from pathlib import Path

PROBE = r'''
public final class StatusBarProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        require(SdStatusBar.wifiStrengthToBars(-1) == 3, "unknown wifi strength -> full");
        require(SdStatusBar.wifiStrengthToBars(0) == 0, "0 -> 0");
        require(SdStatusBar.wifiStrengthToBars(20) == 1, "20 -> 1");
        require(SdStatusBar.wifiStrengthToBars(55) == 2, "55 -> 2");
        require(SdStatusBar.wifiStrengthToBars(88) == 3, "88 -> 3");

        require(SdStatusBar.cellSignalToBars(0) == 0, "cell 0");
        require(SdStatusBar.cellSignalToBars(10) == 1, "cell 1");
        require(SdStatusBar.cellSignalToBars(40) == 2, "cell 2");
        require(SdStatusBar.cellSignalToBars(60) == 3, "cell 3");
        require(SdStatusBar.cellSignalToBars(95) == 4, "cell 4");

        require("5G".equals(SdStatusBar.formatCellTechnology("nr")), "nr -> 5G");
        require("4G".equals(SdStatusBar.formatCellTechnology("lte")), "lte -> 4G");
        require("H+".equals(SdStatusBar.formatCellTechnology("hspap")), "hspap -> H+");
        require("3G".equals(SdStatusBar.formatCellTechnology("umts")), "umts -> 3G");
        require("E".equals(SdStatusBar.formatCellTechnology("edge")), "edge -> E");
        require("".equals(SdStatusBar.formatCellTechnology("unknown")), "unknown -> empty");

        SdStatusBar.Snapshot s = new SdStatusBar.Snapshot();
        SdStatusBar.parseNetworkSnapshot(
                "{\"services\":{\"status\":\"read\",\"values\":["
                + "{\"type\":\"wifi\",\"state\":\"idle\",\"strength\":99},"
                + "{\"type\":\"wifi\",\"state\":\"online\",\"strength\":52},"
                + "{\"type\":\"vpn\",\"state\":\"ready\",\"strength\":-1}]}}", s);
        require(s.wifiConnected && s.wifiBars == 2 && s.vpnConnected,
                "network parse: wifi=" + s.wifiConnected + " bars=" + s.wifiBars + " vpn=" + s.vpnConnected);

        SdStatusBar.parseTelephonySnapshot(
                "{\"available\":true,\"online\":true,\"simPresent\":true,"
                + "\"status\":\"registered\",\"technology\":\"lte\",\"signalPercent\":80}", s);
        require(s.cellAvailable && s.cellOnline && s.simPresent && s.cellRegistered
                && s.cellBars == 4 && "4G".equals(s.cellTech), "telephony parse");

        SdStatusBar.parseBluetoothSnapshot(
                "{\"powered\":true,\"devices\":[{\"connected\":false},{\"connected\":true}]}", s);
        require(s.btPowered && s.btConnected, "bluetooth parse");

        SdStatusBar.Snapshot s2 = new SdStatusBar.Snapshot();
        require(!s.sameAs(s2), "distinct snapshots must differ");
        require(s2.sameAs(new SdStatusBar.Snapshot()), "equal snapshots must match");

        String clk = SdStatusBar.formatClock(0L);
        require(clk.length() == 5 && clk.charAt(2) == ':', "clock format HH:mm: " + clk);

        // Adaptive background luminance & contrast checks.
        require(SdStatusBar.relativeLuminance(0xFF000000) == 0.0, "black lum 0");
        require(Math.abs(SdStatusBar.relativeLuminance(0xFFFFFFFF) - 1.0) < 1e-6, "white lum 1");
        require(SdStatusBar.relativeLuminance(0xFFEDEDED) > 0.80, "light gray lum > 0.8");
        require(SdStatusBar.relativeLuminance(0xFF111111) < 0.01, "near-black lum < 0.01");
        require(SdStatusBar.relativeLuminance(0xFF07C160) < SdStatusBar.LUM_TO_DARK_KEEP, "brand green stays mid-tone");
        require(SdStatusBar.relativeLuminance(0xFFFB7299) < SdStatusBar.LUM_TO_DARK_KEEP, "brand pink stays mid-tone");
        require(SdStatusBar.relativeLuminance(0xFF1677FF) < SdStatusBar.LUM_TO_DARK_KEEP, "brand blue stays mid-tone");

        require(SdStatusBar.compositeOver(0x00FFFFFF, 0xFF112233) == 0xFF112233, "transparent fg keeps bg");
        require(SdStatusBar.compositeOver(0xFF445566, 0xFF112233) == 0xFF445566, "opaque fg replaces bg");
        int dimmed50 = SdStatusBar.compositeDim(0xFFFFFFFF, 0.5f);
        require(SdStatusBar.relativeLuminance(dimmed50) < 0.25 && SdStatusBar.relativeLuminance(dimmed50) > 0.18,
                "50% dim white lum: " + SdStatusBar.relativeLuminance(dimmed50));
        require(SdStatusBar.compositeDim(0xFFFFFFFF, 0.0f) == 0xFFFFFFFF, "0% dim keeps white");

        // No sample -> preserves declared flag.
        require(SdStatusBar.resolveDarkIcons(true, false, 0xFF000000, false), "no sample keeps true");
        require(!SdStatusBar.resolveDarkIcons(false, false, 0xFFFFFFFF, true), "no sample keeps false");

        // Clearly light background overrides missing LIGHT_STATUS_BAR flag.
        require(SdStatusBar.resolveDarkIcons(false, true, 0xFFFFFFFF, false), "white forces dark icons");
        require(SdStatusBar.resolveDarkIcons(false, true, 0xFFEDEDED, false), "#EDEDED forces dark icons");

        // Clearly dark background overrides stale LIGHT_STATUS_BAR flag.
        require(!SdStatusBar.resolveDarkIcons(true, true, 0xFF000000, true), "black forces white icons");
        require(!SdStatusBar.resolveDarkIcons(true, true, 0xFF111111, true), "#111111 forces white icons");

        // Saturated mid-tone brand colors honor declared flag (even transitioning from dark icons).
        require(!SdStatusBar.resolveDarkIcons(false, true, 0xFF1677FF, true), "blue keeps declared white icons");
        require(!SdStatusBar.resolveDarkIcons(false, true, 0xFFFF5000, true), "orange keeps declared white icons");
        require(!SdStatusBar.resolveDarkIcons(false, true, 0xFFFB7299, true), "pink keeps declared white icons");
        require(!SdStatusBar.resolveDarkIcons(false, true, 0xFF07C160, true), "green keeps declared white icons");
        require(SdStatusBar.resolveDarkIcons(true, true, 0xFF888888, false), "mid-gray honors declared dark icons");

        // Hysteresis bands prevent strobing near boundaries.
        require(!SdStatusBar.resolveDarkIcons(false, true, 0xFFAEAEAE, false), "upper hyst keeps white when prev=false");
        require(SdStatusBar.resolveDarkIcons(false, true, 0xFFAEAEAE, true), "upper hyst keeps dark when prev=true");
        require(SdStatusBar.resolveDarkIcons(true, true, 0xFF6A6A6A, true), "lower hyst keeps dark when prev=true");
        require(!SdStatusBar.resolveDarkIcons(true, true, 0xFF6A6A6A, false), "lower hyst keeps white when prev=false");
        System.out.println("STATUS_BAR=PASS");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    parser.add_argument('--classes', required=True, type=Path, action='append')
    args = parser.parse_args()

    cp_entries = [str(c) for c in args.classes] + [str(args.framework)]
    with tempfile.TemporaryDirectory(prefix='saildroid-status-bar-') as tmp:
        root = Path(tmp)
        src = root / 'StatusBarProbe.java'
        out = root / 'out'
        out.mkdir()
        src.write_text(PROBE.lstrip('\n'), encoding='utf-8')
        subprocess.run([
            'javac', '--release', '8', '-nowarn',
            '-cp', os.pathsep.join(cp_entries),
            '-d', str(out),
            str(src),
        ], check=True)
        run = subprocess.run([
            'java', '-cp', os.pathsep.join([str(out), *cp_entries]),
            'StatusBarProbe',
        ], capture_output=True, text=True, check=True)
        assert 'STATUS_BAR=PASS' in run.stdout, run.stdout + run.stderr
        print(run.stdout.strip())


if __name__ == '__main__':
    main()
