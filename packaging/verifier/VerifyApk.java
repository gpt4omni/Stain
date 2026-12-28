// Stain's binary packages use the same Android apksig library as apksigner.
// The caller checks the returned signer pins and package identity before import.
import com.android.apksig.ApkVerifier;
import com.android.apksig.apk.ApkUtils;
import com.android.apksig.internal.apk.AndroidBinXmlParser;
import com.android.apksig.util.DataSources;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.security.MessageDigest;
import java.security.cert.X509Certificate;
import java.util.HexFormat;
import java.util.TreeSet;

public final class VerifyApk {
    private static String digest(X509Certificate certificate) throws Exception {
        return HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(certificate.getEncoded()));
    }

    private static String attribute(AndroidBinXmlParser xml, String namespace, String key) throws Exception {
        String value = null;
        for (int i = 0; i < xml.getAttributeCount(); i++) {
            if (!key.equals(xml.getAttributeName(i)) || !namespace.equals(xml.getAttributeNamespace(i))) continue;
            if (value != null || xml.getAttributeValueType(i) != AndroidBinXmlParser.VALUE_TYPE_STRING)
                throw new IllegalArgumentException("Unexpected manifest attribute");
            value = xml.getAttributeStringValue(i);
        }
        return value == null ? "" : value;
    }

    private static void field(String value) {
        if (value == null || !value.matches("[ -~]*")) throw new IllegalArgumentException("Invalid field");
        System.out.println(value);
    }

    public static void main(String[] args) throws Exception {
        try (var file = new RandomAccessFile(args[0], "r")) {
            var apk = DataSources.asDataSource(file);
            var result = new ApkVerifier.Builder(apk).build().verify();
            if (!result.isVerified() || result.getSignerCertificates().size() != 1
                    || !(result.isVerifiedUsingV2Scheme() || result.isVerifiedUsingV3Scheme()
                         || result.isVerifiedUsingV31Scheme()))
                throw new IllegalArgumentException("Expected one verified APK signer with a v2 or v3 signature");

            // Check the certificates participating in Android signing-key rotation.
            // Source stamp certificates do not sign the package.
            var certificates = new TreeSet<String>();
            certificates.add(digest(result.getSignerCertificates().get(0)));
            for (var signer : result.getV2SchemeSigners()) certificates.add(digest(signer.getCertificate()));
            for (var signer : result.getV3SchemeSigners()) certificates.add(digest(signer.getCertificate()));
            for (var signer : result.getV31SchemeSigners()) certificates.add(digest(signer.getCertificate()));

            ByteBuffer manifest = ApkUtils.getAndroidManifest(apk);
            var xml = new AndroidBinXmlParser(manifest.duplicate());
            if (xml.next() != AndroidBinXmlParser.EVENT_START_ELEMENT || !"manifest".equals(xml.getName()))
                throw new IllegalArgumentException("Missing manifest");
            field(String.join(",", certificates));
            field(ApkUtils.getPackageNameFromBinaryAndroidManifest(manifest.duplicate()));
            field(Long.toString(ApkUtils.getLongVersionCodeFromBinaryAndroidManifest(manifest.duplicate())));
            field(attribute(xml, "http://schemas.android.com/apk/res/android", "versionName"));
            field(attribute(xml, "", "split"));
        }
    }
}
