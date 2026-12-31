"""Check APK selection when the mirror lists multiple records for one release."""

import unittest

from test_packages import field, listing
from tools import packages as pkg

XAPK = b"https://download.pureapk.com/b/XAPK/example"


class PackageIndex(unittest.TestCase):
    def test_apk_and_xapk_in_either_order(self):
        apk = listing()
        xapk = listing(url=XAPK)
        expected = (42, "2.3.4", "https://download.pureapk.com/b/APK/example")
        self.assertEqual(pkg.latest(xapk + apk), expected)
        self.assertEqual(pkg.latest(apk + xapk), expected)

    def test_conflicting_apk_urls(self):
        other = b"https://download.pureapk.com/b/APK/another"
        for data in (listing() + listing(url=other), listing(extra=field(9, other))):
            with self.subTest(data=data), self.assertRaises(pkg.Error):
                pkg.latest(data)

    def test_preserves_exact_url_length(self):
        url = b"https://download.pureapk.com/b/APK/" + b"a" * 200 + b"R"
        data = listing(url=url)
        self.assertEqual(pkg.latest(data)[2], url.decode())
        for length in range(len(data)):
            with self.assertRaises(pkg.Error):
                pkg.latest(data[:length])

    def test_no_fallback_to_older_apk(self):
        newest = listing(43, url=XAPK)
        with self.assertRaises(pkg.Error):
            pkg.latest(newest + listing())

    def test_conflicting_labels_for_same_code(self):
        xapk = listing(name="2.3.5", url=XAPK)
        with self.assertRaises(pkg.Error):
            pkg.latest(xapk + listing())
