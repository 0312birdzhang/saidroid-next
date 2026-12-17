#!/usr/bin/env python3
"""Verify M6 Maliit IME anti-occlusion layout for RESIZE, UNSPECIFIED, PAN, Dialog, and BottomSheet windows."""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile


PROBE = r'''
import android.graphics.Rect;
import android.view.WindowManager;

public final class ImeInsetsPanProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        final int H = 2160;
        final int TOP = 72;
        final int KB = 720;

        Rect frame = new Rect();
        Rect content = new Rect();
        Rect visible = new Rect();

        // 1. Full-height Activity with ADJUST_RESIZE
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
        lp.type = WindowManager.LayoutParams.TYPE_BASE_APPLICATION;
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        Rect full = new Rect(0, 0, 1080, H);
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(frame.equals(full), "Full RESIZE frame should stay full: " + frame);
        require(content.bottom == KB && visible.bottom == KB,
                "Full RESIZE insets mismatch: c=" + content.bottom + " v=" + visible.bottom);

        // 2. Full-height Activity with ADJUST_UNSPECIFIED (default 0x00) -> resize so input bars rise above Maliit
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_UNSPECIFIED;
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(content.bottom == KB && visible.bottom == KB,
                "Full UNSPECIFIED should resize: c=" + content.bottom + " v=" + visible.bottom);

        // 3. Full-height Activity with ADJUST_PAN -> content untouched, visible inset triggers ViewRootImpl pan
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_PAN;
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(content.bottom == 0 && visible.bottom == KB,
                "Full PAN mismatch: c=" + content.bottom + " v=" + visible.bottom);

        // 4. Full-height Activity with ADJUST_NOTHING -> untouched
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING;
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(content.bottom == 0 && visible.bottom == 0, "ADJUST_NOTHING should leave insets zero");

        // 5. Floating BottomSheet Dialog (600px tall at bottom) -> shifts upward completely above Maliit
        WindowManager.LayoutParams sheet = new WindowManager.LayoutParams();
        sheet.type = WindowManager.LayoutParams.TYPE_APPLICATION;
        sheet.flags = WindowManager.LayoutParams.FLAG_DIM_BEHIND;
        sheet.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        Rect sheetBase = new Rect(0, 1560, 1080, 2160);
        SdWindowSession.computeImeLayout(sheet, sheetBase, H, TOP, KB, frame, content, visible);
        require(frame.top == 840 && frame.bottom == 1440,
                "BottomSheet should shift above Maliit: " + frame);
        require(content.bottom == 0 && visible.bottom == 0,
                "Cleared BottomSheet should have zero remaining overlap");

        // 6. Tall floating Dialog (1800px tall) -> clamped to topInset and reports remaining overlap
        Rect tallBase = new Rect(0, 360, 1080, 2160);
        SdWindowSession.computeImeLayout(sheet, tallBase, H, TOP, KB, frame, content, visible);
        require(frame.top == TOP && frame.bottom == TOP + 1800,
                "Tall dialog should clamp at topInset: " + frame);
        int expectedRemain = (TOP + 1800) - (H - KB);
        require(content.bottom == expectedRemain && visible.bottom == expectedRemain,
                "Tall dialog remaining overlap mismatch: " + content.bottom + " vs " + expectedRemain);

        // 7. Closing Maliit restores exact baseFrame
        SdWindowSession.computeImeLayout(sheet, sheetBase, H, TOP, 0, frame, content, visible);
        require(frame.equals(sheetBase) && content.bottom == 0 && visible.bottom == 0,
                "Closing Maliit did not restore baseFrame: " + frame);

        // 8. Non-focusable toast/overlay without FLAG_ALT_FOCUSABLE_IM is never shifted
        WindowManager.LayoutParams toast = new WindowManager.LayoutParams();
        toast.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
        SdWindowSession.computeImeLayout(toast, sheetBase, H, TOP, KB, frame, content, visible);
        require(frame.equals(sheetBase) && content.bottom == 0 && visible.bottom == 0,
                "Non-focusable window should not move: " + frame);

        // 9. Focusable PopupWindow with INPUT_METHOD_NOT_NEEDED (FLAG_ALT_FOCUSABLE_IM alone) stays untouched
        final int W = 1080;
        Rect display = new Rect();
        WindowManager.LayoutParams noIme = new WindowManager.LayoutParams();
        noIme.type = WindowManager.LayoutParams.TYPE_APPLICATION_PANEL;
        noIme.flags = WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM;
        noIme.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        SdWindowSession.computeImeLayout(noIme, sheetBase, W, H, 0, KB, frame, display, content, visible);
        require(frame.equals(sheetBase) && display.bottom == H && content.bottom == 0 && visible.bottom == 0,
                "INPUT_METHOD_NOT_NEEDED popup should not move: f=" + frame + " d=" + display);

        // 10. WeChat KeyboardHeightProvider (TYPE_APPLICATION_ATTACHED_DIALOG, 0x20018, 0xMATCH_PARENT, ADJUST_RESIZE)
        WindowManager.LayoutParams wxKb = new WindowManager.LayoutParams();
        wxKb.type = WindowManager.LayoutParams.TYPE_APPLICATION_ATTACHED_DIALOG;
        wxKb.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM;
        wxKb.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        Rect probeBase = new Rect(0, 0, 1, H);
        SdWindowSession.computeImeLayout(wxKb, probeBase, W, H, 0, KB, frame, display, content, visible);
        require(frame.top == 0 && frame.bottom == H - KB && frame.width() == 1,
                "WeChat KeyboardWindow frame should shrink to imeTop: " + frame);
        require(display.equals(new Rect(0, 0, W, H - KB)),
                "WeChat KeyboardWindow displayFrame should shrink to imeTop: " + display);
        require(content.bottom == 0 && visible.bottom == 0,
                "Shrunk KeyboardWindow should have zero remaining insets: c=" + content.bottom + " v=" + visible.bottom);
        require(display.bottom - visible.bottom == H - KB,
                "KeyboardWindow visible display bottom mismatch");
        // Compare against host ADJUST_NOTHING Activity (WeChat computes host.bottom - probe.bottom)
        Rect hostFrame = new Rect(), hostDisplay = new Rect(), hostContent = new Rect(), hostVisible = new Rect();
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING;
        SdWindowSession.computeImeLayout(lp, full, W, H, TOP, KB, hostFrame, hostDisplay, hostContent, hostVisible);
        int measuredKb = (hostDisplay.bottom - hostVisible.bottom) - (display.bottom - visible.bottom);
        require(measuredKb == KB, "WeChat measured keyboard height mismatch: " + measuredKb + " vs " + KB);
        // Closing IME restores full frame and displayFrame
        SdWindowSession.computeImeLayout(wxKb, probeBase, W, H, 0, 0, frame, display, content, visible);
        require(frame.equals(probeBase) && display.equals(new Rect(0, 0, W, H)),
                "Closing IME did not restore KeyboardWindow: f=" + frame + " d=" + display);

        // 11. Standard PopupWindow KeyboardHeightProvider WITH FLAG_LAYOUT_IN_SCREEN (0x20108)
        WindowManager.LayoutParams inScreenPopup = new WindowManager.LayoutParams();
        inScreenPopup.type = WindowManager.LayoutParams.TYPE_APPLICATION_PANEL;
        inScreenPopup.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN;
        inScreenPopup.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        SdWindowSession.computeImeLayout(inScreenPopup, probeBase, W, H, 0, KB, frame, display, content, visible);
        require(frame.equals(probeBase) && display.bottom == H,
                "FLAG_LAYOUT_IN_SCREEN popup frame/display should stay full: f=" + frame + " d=" + display);
        require(content.bottom == KB && visible.bottom == KB,
                "FLAG_LAYOUT_IN_SCREEN popup insets mismatch: c=" + content.bottom + " v=" + visible.bottom);
        require(display.bottom - visible.bottom == H - KB,
                "FLAG_LAYOUT_IN_SCREEN popup visible display bottom mismatch");

        // 12. Floating BottomSheet & tall Dialog preserve visible display bottom == H - KB
        SdWindowSession.computeImeLayout(sheet, sheetBase, W, H, TOP, KB, frame, display, content, visible);
        require(display.bottom == H - KB && display.bottom - visible.bottom == H - KB,
                "Shifted BottomSheet visible display bottom mismatch: d=" + display + " v=" + visible);
        SdWindowSession.computeImeLayout(sheet, tallBase, W, H, TOP, KB, frame, display, content, visible);
        require(display.bottom - visible.bottom == H - KB,
                "Tall Dialog visible display bottom mismatch: d=" + display + " v=" + visible);

        // 13. Non-focusable INPUT_METHOD_NEEDED PopupWindow below imeTop shifts upward instead of staying covered
        WindowManager.LayoutParams dropdown = new WindowManager.LayoutParams();
        dropdown.type = WindowManager.LayoutParams.TYPE_APPLICATION_PANEL;
        dropdown.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM;
        dropdown.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        Rect dropBase = new Rect(0, 1200, W, 1700);
        SdWindowSession.computeImeLayout(dropdown, dropBase, W, H, 0, KB, frame, display, content, visible);
        require(frame.top == 940 && frame.bottom == 1440 && display.bottom == 1440,
                "INPUT_METHOD_NEEDED dropdown should shift above IME: f=" + frame + " d=" + display);

        // 14. Extreme keyboard height clamps shrunk subwindow height >= 1 and visible bottom == 0
        SdWindowSession.computeImeLayout(wxKb, probeBase, W, H, 0, H, frame, display, content, visible);
        require(frame.height() >= 1 && display.bottom - visible.bottom == 0,
                "Extreme IME clamp mismatch: f=" + frame + " d=" + display + " v=" + visible);

        System.out.println("IME_INSETS_PAN=PASS|resize=true|unspecified=true|pan=true|bottom_sheet_shift=true|keyboard_provider=true|restore=true");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    spec = importlib.util.spec_from_file_location('fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)

    with tempfile.TemporaryDirectory(prefix='saildroid-ime-pan-') as tmp:
        work = Path(tmp)
        stubs = work / 'stubs'
        (stubs / 'android/os').mkdir(parents=True)
        (stubs / 'android/os/Binder.java').write_text(fixture.BINDER, encoding='utf-8')
        probe = work / 'ImeInsetsPanProbe.java'
        probe.write_text(PROBE, encoding='utf-8')
        out = work / 'out'
        out.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8', '-nowarn',
            '-classpath', cp, '-d', str(out),
            str(stubs / 'android/os/Binder.java'), str(probe),
        ], check=True)
        subprocess.run([
            'java', '-classpath', str(out) + os.pathsep + cp, 'ImeInsetsPanProbe',
        ], check=True, timeout=20)


if __name__ == '__main__':
    main()
