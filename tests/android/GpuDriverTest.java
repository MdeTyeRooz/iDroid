// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.List;

public class GpuDriverTest {
    private static void checkAttempt(Gpu.Attempt a, Gpu.Driver driver, boolean small, boolean adapt,
            Gpu.Probe mode) {
        checkAttempt(a, driver, small, adapt, mode, false);
    }

    private static void checkAttempt(Gpu.Attempt a, Gpu.Driver driver, boolean small, boolean adapt,
            Gpu.Probe mode, boolean full) {
        if (a.driver != driver || a.small != small || a.adapt != adapt || a.probe != mode
                || a.full != full)
            throw new AssertionError(a.name() + " / small=" + a.small + " / " + a.probe);
    }

    private static void checkAttempts() {
        List<Gpu.Driver> system = Arrays.asList(Gpu.Driver.SYSTEM);
        List<Gpu.Driver> bundled = Arrays.asList(Gpu.Driver.TURNIP, Gpu.Driver.SYSTEM, Gpu.Driver.PANVK);
        // All normal drivers, in the requested order, before any small-floor attempt. The
        // phone's small floor then tries everything on the GPU (the compositor and
        // RenderBox), then the compositor on the GPU with RenderBox on the CPU, before the
        // settled apps-on-GPU attempt (gpu-full-try falls to it where a trial did not land).
        List<Gpu.Attempt> phone = Gpu.attempts(Device.PHONE, bundled, true, false, 0);
        checkAttempt(phone.get(0), Gpu.Driver.TURNIP, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(1), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(2), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);
        checkAttempt(phone.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES, true);
        checkAttempt(phone.get(4), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        checkAttempt(phone.get(5), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(phone.get(6), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(phone.get(7), Gpu.Driver.TURNIP, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(8), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(9), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        // A trial that did not land is not tried again: 2 skips everything-on-GPU,
        // 1 skips both full-GPU rungs.
        List<Gpu.Attempt> afterFull = Gpu.attempts(Device.PHONE, bundled, true, false, 2);
        if (afterFull.size() != 9) throw new AssertionError("everything-on-GPU rung not skipped");
        checkAttempt(afterFull.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        List<Gpu.Attempt> afterYes = Gpu.attempts(Device.PHONE, bundled, true, false, 1);
        if (afterYes.size() != 8) throw new AssertionError("full-GPU rungs not skipped");
        checkAttempt(afterYes.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        // A package without the shim still tries the apps on the small floor, and retains
        // the wallpaper and camera path.
        List<Gpu.Attempt> bare = Gpu.attempts(Device.PHONE, system, false, false, 0);
        if (bare.size() != 5) throw new AssertionError("unexpected attempt without shim");
        checkAttempt(bare.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(bare.get(4), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(Gpu.attempts(Device.PHONE, system, true, true, 0).get(0),
                Gpu.Driver.SYSTEM, false, false, Gpu.Probe.APPS);
        List<Gpu.Attempt> watch = Gpu.attempts(Device.WATCH, system, true, false, 0);
        checkAttempt(watch.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(watch.get(2), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        List<Gpu.Attempt> pad = Gpu.attempts(Device.PAD, system, false, false, 0);
        if (pad.size() != 2) throw new AssertionError("iPad without adapter");
        checkAttempt(pad.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(pad.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        // An app-capable driver still wins over wallpaper-only acceleration.
        List<Gpu.Attempt> adapted = Gpu.attempts(Device.PAD, system, true, false, 0);
        if (adapted.size() != 3) throw new AssertionError("iPad with adapter");
        checkAttempt(adapted.get(1), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(adapted.get(2), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(Gpu.attempts(Device.MAC, system, true, false, 0).get(1),
                Gpu.Driver.SYSTEM, true, true, Gpu.Probe.YES);
    }

    public static void main(String[] args) throws Exception {
        checkAttempts();
        // At 8 GB there is no memory warning. The CPU result alone keeps the notice.
        if (!Gpu.Probe.SERVICES.cpuRendering() || !Gpu.Probe.NO_HOST.cpuRendering()
                || !Gpu.Probe.REFUSED.cpuRendering() || Gpu.Probe.YES.cpuRendering()
                || Gpu.Probe.EXPERIMENTAL.cpuRendering()
                || Gpu.Probe.APPS.cpuRendering()) throw new AssertionError("CPU performance notice");
        File home = Files.createTempDirectory("gpu-driver").toFile();
        File driver = new File(home, "gpu-driver"), log = new File(home, "gpu-host.log");
        File isp = new File(home, "root/System/Library/MediaCapture/ISP.mediacapture");
        try {
            List<String> expected = new java.util.ArrayList<>(Arrays.asList(
                    "--gpu", "@dev.idroid.panel.gpu", "--gpu-only", "MercuryPosterExtension",
                    "--gpu-only", "CollectionsPoster"));
            if (!Gpu.serviceOptions(home, true, true).equals(expected)) throw new AssertionError("no ISP");
            List<String> noCapture = Arrays.asList("--gpu", "@dev.idroid.panel.gpu",
                    "--gpu-not", "cameracaptured");
            if (!Gpu.serviceOptions(home, false, true).equals(noCapture)) throw new AssertionError("no ISP, full");
            Files.createDirectories(isp.getParentFile().toPath());
            Files.createFile(isp.toPath());
            if (!Gpu.serviceOptions(home, true, false).equals(expected)) throw new AssertionError("off, restricted");
            if (!Gpu.serviceOptions(home, false, false).equals(noCapture)) throw new AssertionError("off, full");
            if (!Gpu.serviceOptions(home, false, true).equals(Arrays.asList("--gpu", "@dev.idroid.panel.gpu")))
                throw new AssertionError("on again, full");
            expected.addAll(Arrays.asList("--gpu-only", "cameracaptured"));
            if (!Gpu.serviceOptions(home, true, true).equals(expected)) throw new AssertionError("ISP preview");
            if (!Gpu.preferTurnip(null, "current", Device.PHONE, true)) throw new AssertionError("unstamped null home");
            if (!Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("unstamped soc");
            Files.write(driver.toPath(), Arrays.asList("system", "old"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("upgrade from old system stamp");
            Files.write(driver.toPath(), Arrays.asList("system", "current"));
            if (Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("explicit system overrides soc");
            if (Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("no log");
            Files.write(log.toPath(), Arrays.asList("reims-vgpu: device lost (rt-device-lost)"));
            if (!Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("lost GPU");
            if (Gpu.preferTurnip(home, "new", Device.MAC)) throw new AssertionError("update");
            if (Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("phone");
            Files.write(driver.toPath(), Arrays.asList("turnip", "current"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("remembered");
            Files.write(driver.toPath(), Arrays.asList("panvk", "current"));
            if (Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("panvk");
        } finally {
            for (File f = isp; !f.equals(home); f = f.getParentFile()) Files.deleteIfExists(f.toPath());
            Files.deleteIfExists(log.toPath());
            Files.deleteIfExists(driver.toPath());
            Files.delete(home.toPath());
        }
    }
}
