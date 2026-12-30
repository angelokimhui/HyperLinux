#!/usr/bin/python3
"""D-Bus status bridge for HyperLinux: exposes Android Wi-Fi + SIM state to
Denial's NetworkService (org.freedesktop.NetworkManager) and
MobileNetworkService (org.dmail), using the JSON captured by
hyperlinux-network in /run/hyperlinux/network/."""
import json
import os
import sys
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

NET_DIRS = ("/run/hyperlinux/network", "/etc/hyperlinux/network")
NM = "org.freedesktop.NetworkManager"
NM_PATH = "/org/freedesktop/NetworkManager"
NM_DEVICE = NM_PATH + "/Devices/1"
NM_WIRELESS_IFACE = "org.freedesktop.NetworkManager.Device.Wireless"
NM_DEVICE_IFACE = "org.freedesktop.NetworkManager.Device"
NM_AP_IFACE = "org.freedesktop.NetworkManager.AccessPoint"
NM_AP_PATH = NM_PATH + "/AccessPoint/"
NM_ACTIVE_IFACE = "org.freedesktop.NetworkManager.Connection.Active"
NM_ACTIVE_PATH = NM_PATH + "/ActiveConnection/1"
NM_SETTINGS_IFACE = "org.freedesktop.NetworkManager.Settings"
NM_SETTINGS_PATH = NM_PATH + "/Settings"
NM_CONNECTION_IFACE = "org.freedesktop.NetworkManager.Settings.Connection"
NM_CONNECTION_PATH = NM_SETTINGS_PATH + "/1"
NM_IP4_IFACE = "org.freedesktop.NetworkManager.IP4Config"
NM_IP4_PATH = NM_PATH + "/IP4Config/1"
NM_IP6_PATH = NM_PATH + "/IP6Config/1"
NM_OBJECT_MANAGER = "org.freedesktop.DBus.ObjectManager"
NM_OBJECT_MANAGER_PATH = "/org/freedesktop"
DMAIL = "org.dmail"
DMAIL_PATH = "/org/dmail"
PROPS = "org.freedesktop.DBus.Properties"


def find_state(name):
    for d in NET_DIRS:
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    return None


def load_json(name, default):
    p = find_state(name)
    if not p:
        return default
    try:
        with open(p, encoding="utf-8") as f:
            return json.load(f)
    except Exception:
        return default


def s(v):
    return dbus.String("" if v is None else str(v))


def b(v):
    return dbus.Boolean(bool(v))


def u32(v):
    try:
        return dbus.UInt32(max(0, int(v)))
    except Exception:
        return dbus.UInt32(0)


def u8(v):
    try:
        return dbus.Byte(max(0, min(255, int(v))))
    except Exception:
        return dbus.Byte(0)


def o(v):
    return dbus.ObjectPath(v if v else "/")


def ay(text):
    data = text.encode("utf-8", "replace")[:32] if isinstance(text, str) else bytes(text)[:32]
    return dbus.Array([dbus.Byte(x) for x in data], signature="y")


def rssi_strength(rssi):
    try:
        r = int(rssi)
    except Exception:
        r = -70
    return max(0, min(100, int((r + 90) * 100 / 60)))


def tech_name(raw):
    t = (raw or "").upper()
    if "NR" in t or "5G" in t:
        return "5g"
    if "LTE" in t or "4G" in t:
        return "lte"
    if any(x in t for x in ("HSPA", "HSDPA", "HSUPA", "UMTS", "3G")):
        return "umts"
    if any(x in t for x in ("EDGE", "GPRS", "GSM", "2G")):
        return "gsm"
    return "lte" if t else "none"


def security_flags(sec):
    # helper enum: 0 unknown, 1 open, 2 WEP, 3 WPA2-PSK, 4 WPA3-SAE, 5 EAP
    try:
        sec = int(sec)
    except Exception:
        sec = 0
    flags = 0
    wpa = 0
    rsn = 0
    if sec == 2:
        flags = 0x1
    elif sec == 3:
        flags = 0x1
        wpa = rsn = 0x100  # KEY_MGMT_PSK
    elif sec == 4:
        flags = 0x1
        rsn = 0x400  # KEY_MGMT_SAE
    elif sec == 5:
        flags = 0x1
        rsn = 0x200  # KEY_MGMT_802_1X
    return u32(flags), u32(wpa), u32(rsn)


class Model:
    def __init__(self):
        self.state = load_json("state.json", {}) or {}
        self.wifi = load_json("wifi.json", {}) or {}
        self.cell = load_json("cellular.json", {}) or {}
        self.now = int(time.time())
        self.access_points = self._build_aps()
        self.rebuild_active_ap()

    def rebuild_active_ap(self):
        self.active_ap = None
        for ap in self.access_points:
            if ap["active"]:
                self.active_ap = ap["path"]
                break

    def apply_scan_results(self, results):
        """Merge `iw dev wlan0 scan` results into the cached scan list."""
        w = self.wifi
        old = []
        if w.get("associated") and w.get("ssid"):
            old.append({
                "ssid": w.get("ssid"),
                "bssid": w.get("bssid"),
                "rssi": w.get("rssi", -60),
                "frequency": w.get("frequency", 2412),
                "security": w.get("security", 0),
            })
        merged = []
        seen = set()
        for entry in list(results or []) + old + list(w.get("scans", []) or []):
            if not isinstance(entry, dict):
                continue
            ssid = (entry.get("ssid") or "").strip("\x00")
            bssid = (entry.get("bssid") or "").lower()
            if not ssid and not bssid:
                continue
            key = (bssid or ssid).lower()
            if key in seen:
                continue
            seen.add(key)
            merged.append(entry)
        # Keep the strongest entry per SSID/BSSID, active association last.
        merged.sort(key=lambda a: -rssi_strength(a.get("rssi", -80)))
        w["scans"] = merged
        self.access_points = self._build_aps()
        self.rebuild_active_ap()

    def _build_aps(self):
        w = self.wifi
        raw = []
        seen = set()
        assoc = bool(w.get("associated"))
        active_ssid = w.get("ssid") or ""
        active_bssid = (w.get("bssid") or "").lower()

        def add(entry, active=False):
            ssid = (entry.get("ssid") or "").strip("\x00")
            bssid = (entry.get("bssid") or "").lower()
            if not ssid and not active:
                return
            key = (bssid or ssid).lower()
            if key in seen:
                return
            seen.add(key)
            raw.append({
                "ssid": ssid,
                "bssid": bssid or "00:00:00:00:00:00",
                "rssi": entry.get("rssi", -70),
                "frequency": entry.get("frequency", 0) or 2412,
                "security": entry.get("security", 0),
                "active": active,
            })

        if assoc and active_ssid:
            add({"ssid": active_ssid, "bssid": active_bssid, "rssi": w.get("rssi", -60),
                 "frequency": w.get("frequency", 2412), "security": w.get("security", 0)}, True)
        for entry in w.get("scans", []) or []:
            if not isinstance(entry, dict):
                continue
            is_active = assoc and ((active_bssid and (entry.get("bssid") or "").lower() == active_bssid)
                                   or (not active_bssid and (entry.get("ssid") or "") == active_ssid))
            add(entry, is_active)
        if assoc and not raw:
            add({"ssid": active_ssid or "Wi-Fi", "bssid": active_bssid,
                 "rssi": w.get("rssi", -60), "frequency": w.get("frequency", 2412),
                 "security": w.get("security", 0)}, True)
        # active AP first, then strongest
        raw.sort(key=lambda a: (0 if a["active"] else 1, -rssi_strength(a["rssi"])))
        for i, ap in enumerate(raw, 1):
            ap["path"] = f"{NM_AP_PATH}{i}"
        return raw

    def wifi_associated(self):
        if self.wifi.get("associated"):
            return True
        if self.wifi.get("ssid"):
            return True
        return False

    def wifi_powered(self):
        return bool(self.wifi.get("powered")) or self.wifi_associated()

    def network_online(self):
        if self.wifi_associated():
            return True
        # any interface listed by the helper (mobile fallback route)
        return bool(self.state.get("interfaces"))

    def active_connection(self):
        return NM_ACTIVE_PATH if self.wifi_associated() else "/"

    def ap_props(self, ap):
        flags, wpa, rsn = security_flags(ap["security"])
        return {
            "Ssid": ay(ap["ssid"]),
            "Flags": flags,
            "WpaFlags": wpa,
            "RsnFlags": rsn,
            "Strength": u8(rssi_strength(ap["rssi"])),
            "Frequency": u32(ap["frequency"]),
            "HwAddress": s(ap["bssid"]),
            "MaxBitrate": u32(0),
        }

    def manager_props(self):
        assoc = self.wifi_associated()
        return {
            "WirelessEnabled": b(self.wifi_powered()),
            "WirelessHardwareEnabled": b(True),
            "WwanEnabled": b(bool(self.cell.get("mobile_data", False))),
            "WwanHardwareEnabled": b(True),
            "State": u32(70 if assoc else 20),
            "Connectivity": u32(4 if self.network_online() else 1),
            "ActiveConnections": dbus.Array([o(NM_ACTIVE_PATH)] if assoc else [], signature="o"),
            "PrimaryConnection": o(NM_ACTIVE_PATH if assoc else "/"),
            "PrimaryConnectionType": s("802-11-wireless" if assoc else "gsm"),
            "Metered": u32(2 if assoc else 3),
            "ConnectivityCheckUri": s(""),
        }

    def wifi_interface_info(self):
        for iface in self.state.get("interfaces") or []:
            if iface.get("name") == "wlan0" or iface.get("transport") == "wifi":
                return iface
        for iface in self.state.get("interfaces") or []:
            if iface.get("transport") == "cellular":
                return iface
        return {}

    def ip4_props(self):
        iface = self.wifi_interface_info()
        addr = iface.get("address") or ""
        address, _, prefix = addr.partition("/")
        try:
            prefix = int(prefix or "24")
        except Exception:
            prefix = 24
        addresses = []
        if address:
            addresses.append(dbus.Dictionary({
                "address": s(address),
                "prefix": u32(prefix),
            }, signature="sv"))
        dns = []
        for server in (iface.get("dns") or []):
            if ":" in str(server):
                continue
            dns.append(dbus.Dictionary({"address": s(server)}, signature="sv"))
        return {
            "AddressData": dbus.Array(addresses, signature="a{sv}"),
            "Gateway": s(iface.get("gateway") or ""),
            "NameserverData": dbus.Array(dns, signature="a{sv}"),
        }

    def connection_settings(self):
        w = self.wifi
        ssid = (w.get("ssid") or "HyperLinux").encode("utf-8")
        sec = int(w.get("security") or 0)
        key_mgmt = "wpa-psk" if sec == 3 else ("sae" if sec == 4 else ("wpa-eap" if sec == 5 else "none"))
        return dbus.Dictionary({
            "connection": dbus.Dictionary({
                "id": s(w.get("ssid") or "HyperLinux"),
                "uuid": s("hyperlinux-wifi"),
                "type": s("802-11-wireless"),
                "autoconnect": b(True),
                "metered": dbus.Int32(2),
            }, signature="sv"),
            "802-11-wireless": dbus.Dictionary({
                "ssid": dbus.Array([dbus.Byte(x) for x in ssid], signature="y"),
                "mode": s("infrastructure"),
            }, signature="sv"),
            "802-11-wireless-security": dbus.Dictionary({
                "key-mgmt": s(key_mgmt),
            }, signature="sv"),
            "ipv4": dbus.Dictionary({"method": s("auto")}, signature="sv"),
            "ipv6": dbus.Dictionary({"method": s("auto")}, signature="sv"),
        }, signature="sa{sv}")

    def device_props(self):
        assoc = self.wifi_associated()
        return {
            "DeviceType": u32(2),
            "Interface": s("wlan0"),
            "State": u32(100 if assoc else 30),
            "ActiveConnection": o(NM_ACTIVE_PATH if assoc else "/"),
            "Managed": b(True),
            "Autoconnect": b(True),
            "Driver": s("wlan0"),
            "IpInterface": s("wlan0"),
            "Ip4Config": o(NM_IP4_PATH if assoc else "/"),
            "Ip6Config": o("/"),
            "Ip4Connectivity": u32(4 if assoc else 0),
            "Ip6Connectivity": u32(0),
            "StateReason": u32(0),
        }

    def wireless_props(self):
        assoc = self.wifi_associated()
        ap_paths = [o(ap["path"]) for ap in self.access_points]
        return {
            "HwAddress": s(self.wifi.get("bssid") or "00:00:00:00:00:00"),
            "AccessPoints": dbus.Array(ap_paths, signature="o"),
            "ActiveAccessPoint": o(self.active_ap or "/") if assoc else o("/"),
            "LastScan": dbus.Int64(self.now),
            "Mode": s("infrastructure"),
            "Bitrate": u32(self.wifi.get("link_speed") or 0),
        }

    def active_props(self):
        return {
            "Id": s(self.wifi.get("ssid") or "HyperLinux"),
            "Uuid": s("hyperlinux-wifi"),
            "Type": s("802-11-wireless"),
            "State": u32(2),
            "Connection": o(NM_CONNECTION_PATH if self.wifi_associated() else "/"),
            "Default": b(True),
            "Devices": dbus.Array([o(NM_DEVICE)], signature="o"),
        }

    def cellular_props(self):
        sims = self.cell.get("sims") or []
        if not sims:
            # fall back to state.json summary
            sims = (self.state.get("cellular") or {}).get("sims") or []
        data_slot = self.cell.get("data_slot", 1)
        active = None
        for sim in sims:
            if sim.get("slot") == data_slot and sim.get("status"):
                active = sim
                break
        if active is None:
            for sim in sims:
                if sim.get("status"):
                    active = sim
                    break
        enabled = bool(self.cell.get("mobile_data", False))
        if active is None:
            state = "no-sim"
            tech = "none"
            signal = 0
            operator = ""
        else:
            status = active.get("status")
            if status == 0:
                state = "off"
            elif status == 2:
                state = "searching"
            else:
                state = "registered"
            tech = tech_name(active.get("network"))
            bars = int(active.get("bars") or 0)
            signal = max(1, min(100, bars * 25))
            operator = active.get("carrier") or ""
        modem = {
            "State": s(state),
            "Technology": s(tech),
            "Signal": u8(signal),
            "Operator": s(operator),
            "PinRetries": u32(3),
            "RadioPowered": b(True),
        }
        data = {
            "Enabled": b(enabled),
            "State": s("connected" if enabled and active is not None else ("disconnected" if active is not None else "off")),
        }
        return modem, data


class PropsObject(dbus.service.Object):
    def __init__(self, bus, path, model, properties_fn):
        super().__init__(bus, path)
        self.model = model
        self.properties_fn = properties_fn

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        return self.properties_fn(str(interface))

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        props = self.properties_fn(str(interface))
        if prop in props:
            return props[prop]
        return dbus.String("")

    @dbus.service.method(PROPS, in_signature="ssv", out_signature="")
    def Set(self, interface, prop, value):
        return None


class DmailObject(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, DMAIL_PATH)
        self.model = model
        self.radio_override = None
        self.data_override = None

    def _modem(self):
        modem, data = self.model.cellular_props()
        if self.radio_override is not None:
            modem["RadioPowered"] = b(self.radio_override)
            if not self.radio_override:
                modem["State"] = s("off")
        if self.data_override is not None:
            data["Enabled"] = b(self.data_override)
            data["State"] = s("connected" if self.data_override else "disconnected")
        return modem, data

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        modem, data = self._modem()
        if interface == DMAIL + ".Modem1":
            return modem
        if interface == DMAIL + ".Data1":
            return data
        return {}

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        props = self.GetAll(interface)
        return props.get(prop, dbus.String(""))

    @dbus.service.method(PROPS, in_signature="ssv", out_signature="")
    def Set(self, interface, prop, value):
        if interface == DMAIL + ".Data1" and prop == "Enabled":
            self.data_override = bool(value)
        elif interface == DMAIL + ".Modem1" and prop == "RadioPowered":
            self.radio_override = bool(value)

    @dbus.service.method(DMAIL + ".Data1", in_signature="b", out_signature="")
    def SetEnabled(self, enabled):
        self.data_override = bool(enabled)

    @dbus.service.method(DMAIL + ".Modem1", in_signature="b", out_signature="")
    def SetRadioPower(self, powered):
        self.radio_override = bool(powered)


class NmRoot(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, NM_PATH)
        self.model = model
        self.wireless_override = None
        self.wwan_override = None

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        if interface != NM:
            return {}
        props = self.model.manager_props()
        if self.wireless_override is not None:
            props["WirelessEnabled"] = b(self.wireless_override)
        if self.wwan_override is not None:
            props["WwanEnabled"] = b(self.wwan_override)
        return props

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        return self.GetAll(interface).get(prop, dbus.String(""))

    @dbus.service.method(PROPS, in_signature="ssv", out_signature="")
    def Set(self, interface, prop, value):
        if interface == NM and prop == "WirelessEnabled":
            self.wireless_override = bool(value)
            self._notify()
        elif interface == NM and prop == "WwanEnabled":
            self.wwan_override = bool(value)

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def _notify(self):
        try:
            self.PropertiesChanged(NM, {"WirelessEnabled": b(self.wireless_enabled())}, [])
        except Exception:
            pass

    def wireless_enabled(self):
        if self.wireless_override is not None:
            return self.wireless_override
        return self.model.wifi_powered()

    @dbus.service.method(NM, in_signature="", out_signature="ao")
    def GetDevices(self):
        return dbus.Array([o(NM_DEVICE)], signature="o")

    @dbus.service.method(NM, in_signature="", out_signature="a{ss}")
    def GetPermissions(self):
        return dbus.Dictionary({
            "org.freedesktop.NetworkManager.enable-disable-wifi": s("yes"),
            "org.freedesktop.NetworkManager.network-control": s("yes"),
            "org.freedesktop.NetworkManager.settings.modify.own": s("yes"),
            "org.freedesktop.NetworkManager.settings.modify.system": s("yes"),
        }, signature="ss")

    @dbus.service.method(NM, in_signature="", out_signature="u")
    def CheckConnectivity(self):
        return u32(4 if self.model.network_online() else 1)

    @dbus.service.method(NM, in_signature="ooo", out_signature="o")
    def ActivateConnection(self, connection, device, specific_object):
        return o(NM_ACTIVE_PATH)

    @dbus.service.method(NM, in_signature="a{sa{sv}}ooa{sv}", out_signature="ooa{sv}")
    def AddAndActivateConnection2(self, connection, device, specific_object, options):
        return (o(NM_ACTIVE_PATH), o(NM_ACTIVE_PATH), dbus.Dictionary({}, signature="sv"))

    @dbus.service.method(NM, in_signature="o", out_signature="")
    def DeactivateConnection(self, active_connection):
        return None


class NmDevice(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, NM_DEVICE)
        self.model = model

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        if interface == NM_DEVICE_IFACE:
            return self.model.device_props()
        if interface == NM_WIRELESS_IFACE:
            return self.model.wireless_props()
        return {}

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        props = self.GetAll(interface)
        return props.get(prop, dbus.String(""))

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def _notify_wifi(self):
        try:
            self.PropertiesChanged(NM_WIRELESS_IFACE, {
                "LastScan": dbus.Int64(self.model.now),
                "AccessPoints": dbus.Array([o(ap["path"]) for ap in self.model.access_points], signature="o"),
            }, [])
        except Exception:
            pass

    def _linux_scan(self):
        import shutil
        import subprocess
        iw = shutil.which("iw") or "/usr/sbin/iw"
        try:
            out = subprocess.run([iw, "dev", "wlan0", "scan"], capture_output=True, text=True, timeout=6).stdout
        except Exception as exc:
            print(f"network-dbus: iw scan failed: {exc}", flush=True)
            return []
        results = []
        cur = None
        security = 0
        in_rsn = False
        in_wpa = False
        for raw in out.splitlines():
            line = raw.strip()
            if line.startswith("BSS "):
                if cur:
                    cur["security"] = security
                    results.append(cur)
                bssid = line.split()[1].split("(")[0].lower()
                cur = {"ssid": "", "bssid": bssid, "rssi": -80, "frequency": 2412, "security": 0}
                security = 0
                in_rsn = in_wpa = False
            elif cur is None:
                continue
            elif line.startswith("SSID:"):
                cur["ssid"] = line.split(":", 1)[1].strip()
            elif line.startswith("freq:"):
                try: cur["frequency"] = int(float(line.split(":", 1)[1].split()[0]))
                except Exception: pass
            elif line.startswith("signal:"):
                try: cur["rssi"] = int(float(line.split(":", 1)[1].split()[0]))
                except Exception: pass
            elif line.startswith("RSN:"):
                in_rsn, in_wpa = True, False
                security = max(security, 3)
            elif line.startswith("WPA:"):
                in_wpa, in_rsn = True, False
                security = max(security, 2)
            elif line.startswith("capability:"):
                if "Privacy" in line and security == 0:
                    security = 1
            elif in_rsn or in_wpa:
                if "SAE" in line:
                    security = 4
                elif "PSK" in line:
                    security = max(security, 3)
                elif "EAP" in line:
                    security = 5
        if cur:
            cur["security"] = security
            results.append(cur)
        return [r for r in results if r.get("ssid")]

    @dbus.service.method(NM_WIRELESS_IFACE, in_signature="a{sv}", out_signature="")
    def RequestScan(self, options):
        results = self._linux_scan()
        if results:
            self.model.apply_scan_results(results)
            self.model.now = int(time.time())
            print(f"network-dbus: scanned {len(results)} AP(s), kept {len(self.model.access_points)}", flush=True)
        self._notify_wifi()
        return None

    @dbus.service.method(NM_WIRELESS_IFACE, in_signature="", out_signature="ao")
    def GetAccessPoints(self):
        return dbus.Array([o(ap["path"]) for ap in self.model.access_points], signature="o")

    @dbus.service.method(NM_WIRELESS_IFACE, in_signature="", out_signature="ao")
    def GetAllAccessPoints(self):
        return self.GetAccessPoints()


class NmAp(dbus.service.Object):
    def __init__(self, bus, model, ap):
        super().__init__(bus, ap["path"])
        self.model = model
        self.ap = ap

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        if interface == NM_AP_IFACE:
            return self.model.ap_props(self.ap)
        return {}

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        return self.GetAll(interface).get(prop, dbus.String(""))


class NmActive(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, NM_ACTIVE_PATH)
        self.model = model

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        if interface in (NM_ACTIVE_IFACE, "org.freedesktop.NetworkManager.Connection.Active"):
            return self.model.active_props()
        return {}

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        return self.GetAll(interface).get(prop, dbus.String(""))


class NmSettings(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, NM_SETTINGS_PATH)
        self.model = model

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        return {}

    @dbus.service.method(NM_SETTINGS_IFACE, in_signature="", out_signature="ao")
    def ListConnections(self):
        return dbus.Array([], signature="o")

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, prop):
        return dbus.String("")


class NmConnection(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, NM_CONNECTION_PATH)
        self.model = model

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        return {}

    @dbus.service.method(NM_CONNECTION_IFACE, in_signature="", out_signature="a{sa{sv}}")
    def GetSettings(self):
        return self.model.connection_settings()

    @dbus.service.method(NM_CONNECTION_IFACE, in_signature="a{sa{sv}}", out_signature="")
    def Update(self, settings):
        return None

    @dbus.service.method(NM_CONNECTION_IFACE, in_signature="a{sa{sv}}u", out_signature="")
    def Update2(self, settings, flags):
        return None

    @dbus.service.method(NM_CONNECTION_IFACE, in_signature="s", out_signature="a{sa{sv}}")
    def GetSecrets(self, setting_name):
        return {}

    @dbus.service.method(NM_CONNECTION_IFACE, in_signature="", out_signature="")
    def Delete(self):
        return None


class NmObjectManager(dbus.service.Object):
    def __init__(self, bus, model):
        super().__init__(bus, NM_OBJECT_MANAGER_PATH)
        self.model = model

    @dbus.service.method(NM_OBJECT_MANAGER, in_signature="", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        model = self.model
        assoc = model.wifi_associated()
        objects = {
            dbus.ObjectPath(NM_PATH): {
                s(NM): dbus.Dictionary(model.manager_props(), signature="sv"),
            },
            dbus.ObjectPath(NM_DEVICE): {
                s(NM_DEVICE_IFACE): dbus.Dictionary(model.device_props(), signature="sv"),
                s(NM_WIRELESS_IFACE): dbus.Dictionary(model.wireless_props(), signature="sv"),
            },
            dbus.ObjectPath(NM_ACTIVE_PATH): {
                s(NM_ACTIVE_IFACE): dbus.Dictionary(model.active_props(), signature="sv"),
            },
            dbus.ObjectPath(NM_SETTINGS_PATH): {
                s(NM_SETTINGS_IFACE): dbus.Dictionary({}, signature="sv"),
            },
            dbus.ObjectPath(NM_CONNECTION_PATH): {
                s(NM_CONNECTION_IFACE): dbus.Dictionary({}, signature="sv"),
            },
        }
        if assoc:
            objects[dbus.ObjectPath(NM_IP4_PATH)] = {
                s(NM_IP4_IFACE): dbus.Dictionary(model.ip4_props(), signature="sv"),
            }
        for ap in model.access_points:
            objects[dbus.ObjectPath(ap["path"])] = {
                s(NM_AP_IFACE): dbus.Dictionary(model.ap_props(ap), signature="sv"),
            }
        return dbus.Dictionary({
            path: dbus.Dictionary(ifaces, signature="sa{sv}")
            for path, ifaces in objects.items()
        }, signature="oa{sa{sv}}")


class NmActiveList(dbus.service.Object):
    pass


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    model = Model()
    names = [
        dbus.service.BusName(NM, bus, do_not_queue=True),
        dbus.service.BusName(DMAIL, bus, do_not_queue=True),
    ]
    objs = [
        NmRoot(bus, model),
        NmDevice(bus, model),
        NmActive(bus, model),
        NmSettings(bus, model),
        NmConnection(bus, model),
        NmObjectManager(bus, model),
        DmailObject(bus, model),
    ]
    for ap in model.access_points:
        objs.append(NmAp(bus, model, ap))
    print(f"network-dbus: owning NetworkManager + dmail, {len(model.access_points)} AP(s), "
          f"wifi_associated={model.wifi_associated()} cell={model.cellular_props()[0].get('State')}", flush=True)
    loop = GLib.MainLoop()

    def on_term(*_):
        loop.quit()
    for sig in (__import__("signal").SIGTERM, __import__("signal").SIGINT, __import__("signal").SIGHUP):
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, sig, on_term)
    loop.run()


if __name__ == "__main__":
    main()
