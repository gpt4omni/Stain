"""Synthetic session bus. Never contact Flatpak or a running portal."""

import os
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools.update_portal import FlatpakUpdates, MONITOR, PORTAL, ROOT


class Variant:
    def __init__(self, signature, value):
        self.signature, self.value = signature, value

    def get_type_string(self):
        return self.signature

    def unpack(self):
        return self.value


class Updates(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ, FLATPAK_ID="io.github.gpt4omni.Stain")
        env.start()
        self.addCleanup(env.stop)
        self.gio = Mock()
        self.gio.bus_watch_name.return_value = 13
        self.bus = Mock(spec=["call", "call_finish", "get_unique_name", "signal_subscribe",
                              "signal_unsubscribe"])
        self.bus.get_unique_name.return_value = ":1.21"
        self.bus.signal_subscribe.return_value = 10
        self.bus.call_finish.side_effect = self.finish
        self.events = []
        glib = SimpleNamespace(Variant=Variant, VariantType=SimpleNamespace(new=str), Error=OSError)
        self.updates = FlatpakUpdates(self.gio, glib, lambda *event: self.events.append(event))
        self.addCleanup(self.updates.close)

    @staticmethod
    def finish(result):
        if isinstance(result, Exception):
            raise result
        return result

    def start(self):
        self.updates.check()
        self.assertEqual(self.updates.state, "checking")
        args = self.gio.bus_watch_name.call_args.args
        self.assertEqual(args[:3], (self.gio.BusType.SESSION, PORTAL, self.gio.BusNameWatcherFlags.AUTO_START))
        args[3](self.bus, PORTAL, ":1.7")
        call = self.bus.call.call_args.args
        self.assertEqual(call[:4], (":1.7", ROOT, PORTAL, "CreateUpdateMonitor"))
        self.assertEqual((call[4].signature, call[5]), ("(a{sv})", "(o)"))
        token = call[4].value[0]["handle_token"]
        self.assertEqual(token.signature, "s")
        self.path = ROOT + "/update_monitor/1_21/" + token.value
        sub = self.bus.signal_subscribe.call_args.args
        self.assertEqual(sub[:4], (":1.7", MONITOR, None, self.path))
        self.signal = sub[6]
        self.reply = lambda value: call[9](self.bus, value, call[10])

    def offer(self, running="one", local="one", remote="two"):
        info = {"running-commit": running, "local-commit": local, "remote-commit": remote}
        self.signal(self.bus, ":1.7", self.path, MONITOR, "UpdateAvailable", Variant("(a{sv})", (info,)))

    def progress(self, **info):
        self.signal(self.bus, ":1.7", self.path, MONITOR, "Progress", Variant("(a{sv})", (info,)))

    def available(self):
        self.start()
        self.reply(Variant("(o)", (self.path,)))
        self.assertEqual(self.updates.state, "monitoring")
        self.updates.update()
        self.offer()
        self.assertEqual(self.updates.state, "available")
        self.assertEqual(self.bus.call.call_count, 1)

    def test_explicit_install_and_final_signal(self):
        self.available()
        self.updates.update("wayland:window")
        self.updates.update()
        self.updates.check()
        self.assertEqual(self.bus.call.call_count, 2)
        call = self.bus.call.call_args.args
        self.assertEqual(call[:4], (":1.7", self.path, MONITOR, "Update"))
        self.assertEqual((call[4].signature, call[4].value), ("(sa{sv})", ("wayland:window", {})))
        call[9](self.bus, Variant("()", ()), call[10])
        self.progress(status=0, progress=100, op=0, n_ops=2)
        self.offer(local="two")
        self.assertEqual(self.updates.state, "updating")
        self.progress(status=2)
        self.assertEqual(self.updates.state, "updated")
        self.assertIn("reopen", self.events[-1][1])
        self.assertEqual(self.bus.call.call_args.args[:4], (":1.7", self.path, MONITOR, "Close"))
        self.updates.close()
        self.gio.bus_unwatch_name.assert_called_once_with(13)
        self.bus.signal_unsubscribe.assert_called_once_with(10)
        self.assertEqual(self.bus.call.call_count, 3)

    def test_no_offer_from_silence_equal_commits_or_unrelated_signals(self):
        self.start()
        self.reply(Variant("(o)", (self.path,)))
        self.offer(remote="one")
        self.offer(remote=None)
        self.progress(status=2)
        self.signal(self.bus, ":1.6", self.path, MONITOR, "UpdateAvailable", Variant("(s)", ("bogus",)))
        self.updates.update()
        self.assertEqual(self.updates.state, "monitoring")
        self.assertEqual(self.bus.call.call_count, 1)

    def test_early_offer_and_existing_install(self):
        self.start()
        self.offer()
        self.assertEqual(self.updates.state, "checking")
        self.reply(Variant("(o)", (self.path,)))
        self.assertEqual(self.updates.state, "available")
        self.offer(local="two")
        self.updates.update()
        self.assertEqual(self.updates.state, "updated")
        self.assertEqual(self.bus.call.call_args.args[3], "Close")

    def test_other_package_and_missing_portal(self):
        with patch.dict(os.environ, FLATPAK_ID="other"):
            self.updates.check()
            self.gio.bus_watch_name.assert_not_called()
        self.updates.check()
        self.gio.bus_watch_name.call_args.args[4](None, PORTAL)
        self.assertEqual(self.updates.state, "unavailable")
        self.assertIn("app store", self.events[-1][1])
        self.bus.call.assert_not_called()

    def test_creation_failure_and_unexpected_handle(self):
        self.start()
        self.reply(OSError("private detail"))
        self.assertEqual(self.updates.state, "unavailable")
        self.start()
        self.reply(Variant("(o)", ("/unrelated",)))
        self.updates.update()
        self.assertEqual(self.updates.state, "unavailable")
        self.assertEqual(self.bus.call.call_count, 2)
        self.assertNotIn("private detail", str(self.events))

    def test_closed_during_creation(self):
        self.start()
        self.updates.close()
        self.reply(Variant("(o)", (self.path,)))
        self.offer()
        self.assertEqual(self.bus.call.call_args.args[3], "Close")
        self.assertEqual(self.updates.state, "closed")
        self.assertEqual(len(self.events), 1)

    def test_empty_transaction_and_failed_update(self):
        self.available()
        self.updates.update()
        self.progress(status=1)
        self.assertEqual(self.updates.state, "current")
        self.offer()
        self.updates.update()
        self.progress(status=3, error="org.freedesktop.DBus.Error.NotSupported", error_message="private")
        self.assertEqual(self.updates.state, "error")
        self.assertIn("app store", self.events[-1][1])
        self.assertNotIn("private", str(self.events))

    def test_async_denial(self):
        self.available()
        self.updates.update()
        call = self.bus.call.call_args.args
        call[9](self.bus, OSError("denied"), call[10])
        self.assertEqual(self.updates.state, "error")

    def test_portal_disappears_during_update(self):
        self.available()
        self.updates.update()
        call = self.bus.call.call_args.args
        self.gio.bus_watch_name.call_args.args[4](self.bus, PORTAL)
        call[9](self.bus, OSError("disconnected"), call[10])
        self.progress(status=2)
        self.assertEqual(self.updates.state, "unavailable")


if __name__ == "__main__":
    unittest.main()
