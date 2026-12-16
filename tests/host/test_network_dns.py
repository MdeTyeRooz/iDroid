# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise NetworkLink's DNS publisher with real files and host Android stubs."""

from pathlib import Path
from fnmatch import fnmatchcase
import re
import subprocess
import sys
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

# Only platform types and the unused Wi-Fi notification are substituted. Compile
# the whole production NetworkLink; invoke its publisher without a network service.
STUBS = {
    "android.content.Context": """
        public Context getApplicationContext() { return this; }
        public <T> T getSystemService(Class<T> type) { return null; }
    """,
    "android.net.Network": "",
    "android.net.ConnectivityManager": """
        public static class NetworkCallback {
            public void onLost(Network network) {}
            public void onLinkPropertiesChanged(Network network, LinkProperties properties) {}
        }
        public Network getActiveNetwork() { return null; }
        public LinkProperties getLinkProperties(Network network) { return null; }
        public void registerDefaultNetworkCallback(NetworkCallback callback) {}
        public void unregisterNetworkCallback(NetworkCallback callback) {}
    """,
    "android.net.LinkAddress": """
        public java.net.InetAddress getAddress() { return null; }
        public int getPrefixLength() { return 0; }
    """,
    "android.net.IpPrefix": "public java.net.InetAddress getAddress() { return null; }",
    "android.net.RouteInfo": """
        public boolean isDefaultRoute() { return false; }
        public IpPrefix getDestination() { return null; }
        public java.net.InetAddress getGateway() { return null; }
    """,
    "android.net.LinkProperties": """
        private java.util.List<java.net.InetAddress> dns = java.util.Collections.emptyList();
        private String name;
        private boolean active;
        public java.util.List<LinkAddress> getLinkAddresses() { return java.util.Collections.emptyList(); }
        public java.util.List<RouteInfo> getRoutes() { return java.util.Collections.emptyList(); }
        public void setDnsServers(java.util.Collection<java.net.InetAddress> servers) {
            dns = new java.util.ArrayList<>(servers);
        }
        public java.util.List<java.net.InetAddress> getDnsServers() { return dns; }
        public void setPrivateDnsServerName(String value) { name = value; }
        public String getPrivateDnsServerName() { return name; }
        public void setUsePrivateDns(boolean value) { active = value; }
        public boolean isPrivateDnsActive() { return active; }
    """,
    "android.os.Build": "public static class VERSION { public static final int SDK_INT = 33; }",
    "android.util.Log": "public static int w(String tag, String message, Throwable cause) { return 0; }",
    "dev.idroid.panel.WifiLink": "static void refresh() {}",
}

# This driver also runs on Android with the real platform classes. Only its
# locally constructed LinkProperties are used; no network state is queried.
DRIVER = r"""package dev.idroid.panel;

import android.net.LinkProperties;
import java.io.File;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.Arrays;

public final class NetworkDnsReplay {
    static Object link;
    static Method publish;
    static Path dns, staging;
    static final byte[] FIRST = "192.0.2.1\n".getBytes(StandardCharsets.UTF_8);
    static final byte[] SECOND = "192.0.2.2\n".getBytes(StandardCharsets.UTF_8);

    static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    static LinkProperties properties(int last, String policy) throws Exception {
        LinkProperties p = new LinkProperties();
        p.setDnsServers(Arrays.asList(InetAddress.getByAddress(new byte[]{(byte)192, 0, 2, (byte)last})));
        if (policy.equals("strict"))
            LinkProperties.class.getMethod("setPrivateDnsServerName", String.class).invoke(p, "dns.example");
        if (policy.equals("active"))
            LinkProperties.class.getMethod("setUsePrivateDns", boolean.class).invoke(p, true);
        return policy.equals("offline") ? null : p;
    }

    static void update(LinkProperties p) throws Exception { publish.invoke(link, p); }

    static void expect(byte[] bytes) throws Exception {
        check(Files.isRegularFile(dns) && Arrays.equals(bytes, Files.readAllBytes(dns)),
                "DNS publication missing or different");
    }

    static void block() throws Exception {
        Files.createDirectory(staging);
        Files.createFile(staging.resolve("busy"));
    }

    static void unblock() throws Exception {
        Files.delete(staging.resolve("busy"));
        Files.delete(staging);
    }

    public static void main(String[] args) {
        try {
            run(args);
        } catch (Throwable e) {
            e.printStackTrace();
            System.exit(1);
        }
    }

    static void run(String[] args) throws Exception {
        Path home = Paths.get(args[0]);
        dns = home.resolve("network-dns");
        staging = home.resolve("network-dns.tmp");
        Constructor<NetworkLink> constructor = NetworkLink.class.getDeclaredConstructor(File.class);
        constructor.setAccessible(true);
        link = constructor.newInstance(home.toFile());
        publish = NetworkLink.class.getDeclaredMethod("writeDns", LinkProperties.class);
        publish.setAccessible(true);
        String scenario = args[1];
        String policy = args.length > 2 ? args[2] : "plain";
        LinkProperties p = properties(1, policy);
        byte[] wanted = policy.equals("plain") ? FIRST : new byte[0];

        if (scenario.equals("duplicate")) {
            update(p);
            expect(wanted);
            Path saved = Files.createLink(home.resolve("saved-dns"), dns);
            block();
            update(p);
            expect(wanted);
            check(Files.isSameFile(saved, dns), "duplicate replaced the publication");
            check(Files.exists(staging.resolve("busy")), "duplicate touched staging");
        } else if (scenario.equals("repair")) {
            // Absence is not the empty policy; compare content, not just size.
            update(properties(1, "strict"));
            expect(new byte[0]);
            Files.delete(dns);
            update(properties(1, "strict"));
            expect(new byte[0]);
            update(properties(1, "plain"));
            expect(FIRST);
            Files.write(dns, SECOND);
            update(properties(1, "plain"));
            expect(FIRST);
            update(properties(2, "plain"));
            expect(SECOND);
            // An empty directory is not an already-published empty policy.
            Files.delete(dns);
            Files.createDirectory(dns);
            update(properties(1, "strict"));
            check(!Files.isDirectory(dns), "directory mistaken for an empty policy");
            update(properties(1, "strict"));
            expect(new byte[0]);
        } else if (scenario.equals("changed")) {
            update(properties(2, "plain"));
            expect(SECOND);
            block();
            update(p);
            check(!Files.exists(dns), "failed change kept the previous network's DNS");
            unblock();
            update(p);
            expect(wanted);
        } else {
            throw new AssertionError("unknown scenario " + scenario);
        }
        System.out.println("PASS " + scenario + " " + policy);
    }
}
"""


class WorkflowSelectionTest(unittest.TestCase):
    def test_fixture_change_enables_android_checks(self):
        workflow = Path(__file__).resolve().parents[2] / ".github/workflows/test.yml"
        case = workflow.read_text(encoding="utf-8").split('case "$f" in', 1)[1].split("esac", 1)[0]
        for patterns, commands in re.findall(r"^\s*([^\n()]+)\)(.*?);;", case, re.M | re.S):
            if any(fnmatchcase("tests/host/test_network_dns.py", p.strip()) for p in patterns.split("|")):
                self.assertIn("android=true", commands)
                return
        self.fail("DNS fixture does not match a workflow filter")


class NetworkDnsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.classes = Path(cls.tmp.name)
        for qualified, body in STUBS.items():
            package, name = qualified.rsplit(".", 1)
            (cls.classes / (name + ".java")).write_text(
                f"package {package}; public class {name} {{{body}}}\n", encoding="utf-8")
        (cls.classes / "NetworkDnsReplay.java").write_text(DRIVER, encoding="utf-8")
        subprocess.run(["javac", "--release", "8", "-Xlint:all", "-Xlint:-options", "-d", cls.classes,
                        *cls.classes.glob("*.java"), PANEL / "NetworkLink.java"], check=True)

    def replay(self, scenario, policy="plain"):
        with tempfile.TemporaryDirectory() as home:
            result = subprocess.run(["java", "-cp", self.classes, "dev.idroid.panel.NetworkDnsReplay",
                                     home, scenario, policy], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_duplicate_servers_survive_staging_failure(self):
        self.replay("duplicate")

    def test_duplicate_empty_policy_survives_staging_failure(self):
        for policy in ("strict", "active", "offline"):
            with self.subTest(policy=policy):
                self.replay("duplicate", policy)

    @unittest.skipIf(sys.platform == "win32", "File.renameTo does not replace existing files on Windows")
    def test_missing_and_changed_files_are_repaired(self):
        self.replay("repair")

    def test_failed_changes_withdraw_old_servers_and_recover(self):
        for policy in ("plain", "strict", "active", "offline"):
            with self.subTest(policy=policy):
                self.replay("changed", policy)


if __name__ == "__main__":
    unittest.main()
