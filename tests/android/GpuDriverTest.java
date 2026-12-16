// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.List;

public class GpuDriverTest {
    private static void checkAttempt(Gpu.Attempt a, Gpu.Driver driver, boolean small, boolean adapt, Gpu.Probe mode) {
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
        // phone's small floor then tries the compositor on the GPU with RenderBox on the CPU
        // before the settled apps-on-GPU attempt (gpu-full-try falls to it if a trial fails).
        List<Gpu.Attempt> phone = Gpu.attempts(Device.PHONE, bundled, true, false, 0);
        checkAttempt(phone.get(0), Gpu.Driver.TURNIP, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(1), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(2), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);
        checkAttempt(phone.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        checkAttempt(phone.get(4), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(phone.get(5), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(phone.get(6), Gpu.Driver.TURNIP, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(7), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(8), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        // A trial that did not land is not tried again: 1 skips the full-GPU rung.
        List<Gpu.Attempt> afterYes = Gpu.attempts(Device.PHONE, bundled, true, false, 1);
        if (afterYes.size() != 8) throw new AssertionError("full-GPU rung not skipped");
        checkAttempt(afterYes.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        // Drawing on the CPU is opt-in: without cpu=true, SERVICES attempts are excluded while
        // the small-floor GPU rungs (Probe.YES and Probe.APPS) remain enabled.
        List<Gpu.Attempt> gpuOnly = Gpu.attempts(Device.PHONE, bundled, true, false, 0, false);
        if (gpuOnly.size() != 7) throw new AssertionError("attempts without CPU drawing: " + gpuOnly.size());
        for (Gpu.Attempt a : gpuOnly)
            if (a.probe.cpuRendering()) throw new AssertionError(a.name() + " draws on the CPU");
        checkAttempt(gpuOnly.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        if (Gpu.attempts(Device.PHONE, bundled, true, false, 0, true).size() != phone.size())
            throw new AssertionError("attempts with CPU drawing allowed");
        // A package without the shim still tries the small-floor compositor/apps rungs, and
        // retains the wallpaper and camera path.
        List<Gpu.Attempt> bare = Gpu.attempts(Device.PHONE, system, false, false, 0);
        if (bare.size() != 4) throw new AssertionError("unexpected attempt without shim");
        checkAttempt(bare.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        checkAttempt(bare.get(2), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(bare.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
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

        // Remembered small/adapt attempts jump ahead of full-floor probes on the next boot.
        List<Gpu.Attempt> panvkSmall = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP), true, false, 0);
        Gpu.promoteRemembered(panvkSmall, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(panvkSmall.get(0), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        checkAttempt(panvkSmall.get(1), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);

        List<Gpu.Attempt> systemSmall = Gpu.attempts(Device.PHONE, system, true, false, 0);
        Gpu.promoteRemembered(systemSmall, Arrays.asList("system", "current", "small"), "current");
        checkAttempt(systemSmall.get(0), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);

        List<Gpu.Attempt> systemAdapt = Gpu.attempts(Device.PHONE, system, true, false, 0);
        Gpu.promoteRemembered(systemAdapt, Arrays.asList("system", "current", "adapt"), "current");
        checkAttempt(systemAdapt.get(0), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);

        // Stale stamps or an explicit/preferred driver ahead of the saved one are not overridden.
        List<Gpu.Attempt> stale = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM), true, false, 0);
        Gpu.promoteRemembered(stale, Arrays.asList("panvk", "old", "small"), "current");
        checkAttempt(stale.get(0), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);

        List<Gpu.Attempt> overridden = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.SYSTEM, Gpu.Driver.PANVK), true, false, 0);
        Gpu.promoteRemembered(overridden, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(overridden.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);

        // A transient startup timeout does not persist a reduced mode, so the next boot
        // retries the full floor and recovers once the temporary failure clears.
        Gpu.Attempt adaptedAttempt = systemAdapt.get(0);
        if (!Gpu.formatRecord(adaptedAttempt, "current", true).equals("system\ncurrent\nadapt\n"))
            throw new AssertionError("expected persisted adapt mode");
        String afterTimeout = Gpu.formatRecord(adaptedAttempt, "current", false);
        if (!afterTimeout.equals("system\ncurrent\n"))
            throw new AssertionError("timeout must not persist reduced mode: " + afterTimeout);
        List<Gpu.Attempt> recovered = Gpu.attempts(Device.PHONE, system, true, false, 0);
        Gpu.promoteRemembered(recovered, Arrays.asList(afterTimeout.trim().split("\n")), "current");
        checkAttempt(recovered.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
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
            Files.write(driver.toPath(), Arrays.asList("turnip", "current", "small"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("remembered small");
            Files.write(driver.toPath(), Arrays.asList("system", "current", "adapt"));
            if (!Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("lost adapted GPU");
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
