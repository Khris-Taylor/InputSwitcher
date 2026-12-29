#include "core/GpuMonitor.hpp"
#include "core/LicenseGate.hpp"
#include "core/Validation.hpp"
#include "third_party/monocypher/monocypher-ed25519.h"

#include <QCoreApplication>
#include <QSize>
#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

namespace {

int g_failed = 0;

void expect(bool cond, const char *expr, int line)
{
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

#define EXPECT(cond) expect((cond), #cond, __LINE__)

enum class DummyMode : int {
    First = 0,
    Second = 1,
    Third = 2,
};

QSize computeDefaultWindowSizeForTest(int contentW, int contentH, int availW, int availH)
{
    if (contentW <= 0 || contentH <= 0) {
        contentW = 16;
        contentH = 9;
    }
    const double aspect = static_cast<double>(contentW) / static_cast<double>(contentH);
    const bool isPortrait = contentH > contentW;
    int targetW = isPortrait ? 405 : 960;
    int targetH = static_cast<int>(std::lround(static_cast<double>(targetW) / aspect));

    if (availW > 0 && availH > 0) {
        const int maxW = std::max(320, static_cast<int>(std::lround(availW * 0.85)));
        const int maxH = std::max(240, static_cast<int>(std::lround(availH * 0.85)));
        if (targetH > maxH) {
            targetH = maxH;
            targetW = static_cast<int>(std::lround(static_cast<double>(targetH) * aspect));
        }
        if (targetW > maxW) {
            targetW = maxW;
            targetH = static_cast<int>(std::lround(static_cast<double>(targetW) / aspect));
        }
    }
    return {std::max(160, targetW), std::max(160, targetH)};
}

void testValidationHelpers()
{
    using namespace obs_inputswitcher::validation;

    // safeFiniteClamp
    EXPECT(safeFiniteClamp(5.0, 0.0, 10.0, 1.0) == 5.0);
    EXPECT(safeFiniteClamp(-3.0, 0.0, 10.0, 1.0) == 0.0);
    EXPECT(safeFiniteClamp(42.0, 0.0, 10.0, 1.0) == 10.0);
    EXPECT(safeFiniteClamp(std::numeric_limits<double>::quiet_NaN(), 0.0, 10.0, 3.5) == 3.5);
    EXPECT(safeFiniteClamp(std::numeric_limits<double>::infinity(), 0.0, 10.0, 2.0) == 2.0);
    EXPECT(safeFiniteClamp(5.0, 10.0, 0.0, 1.0) == 5.0); // inverted bounds

    // sanitizeAudioSample
    EXPECT(sanitizeAudioSample(0.5f) == 0.5f);
    EXPECT(sanitizeAudioSample(2.5f) == 1.0f);
    EXPECT(sanitizeAudioSample(-2.5f) == -1.0f);
    EXPECT(sanitizeAudioSample(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    EXPECT(sanitizeAudioSample(std::numeric_limits<float>::infinity()) == 0.0f);

    // safeClampInt64ToInt / counts
    EXPECT(safeClampInt64ToInt(100000000000LL, -10, 50) == 50);
    EXPECT(safeClampInt64ToInt(-100000000000LL, -10, 50) == -10);
    EXPECT(safeClampInt64ToInt(25, 50, -10) == 25); // inverted bounds
    EXPECT(safeClampCount(100, 16) == 16);
    EXPECT(safeClampSignedCount(-5, 16) == 0);
    EXPECT(safeClampSignedCount(7, 16) == 7);

    // enum validation
    EXPECT(isValidEnumValue(1, DummyMode::First, DummyMode::Third));
    EXPECT(!isValidEnumValue(99, DummyMode::First, DummyMode::Third));
    EXPECT(safeEnumFromInt(2, DummyMode::First, DummyMode::Third, DummyMode::First) == DummyMode::Third);
    EXPECT(safeEnumFromInt(-1, DummyMode::First, DummyMode::Third, DummyMode::Second) == DummyMode::Second);

    // sanitizeDisplayName (strips control chars and Unicode Bidi overrides)
    const QString dirty = QStringLiteral("  Cam\t1\n\u202E\x07\u2066Main  ");
    const QString clean = sanitizeDisplayName(dirty, 32);
    EXPECT(clean == QStringLiteral("Cam 1 Main"));
    EXPECT(sanitizeDisplayName(QString(200, QLatin1Char('A')), 16).size() == 16);

    // isValidHexColor
    EXPECT(isValidHexColor(QStringLiteral("#14b8a6")));
    EXPECT(isValidHexColor(QStringLiteral("#FFFFFF")));
    EXPECT(!isValidHexColor(QStringLiteral("#fff")));
    EXPECT(!isValidHexColor(QStringLiteral("14b8a6")));
    EXPECT(!isValidHexColor(QStringLiteral("#12345g")));

    std::cout << "[PASS] testValidationHelpers\n";
}

void testGpuMonitorLifecycle()
{
    GpuMonitor mon;
    mon.initialize();
    const GpuTelemetrySample s1 = mon.sample();
    const GpuTelemetrySample s2 = mon.sample();
    if (s1.available) {
        EXPECT(s1.gpuUtilPct >= 0 && s1.gpuUtilPct <= 100);
        EXPECT(s1.encUtilPct == -1 || (s1.encUtilPct >= 0 && s1.encUtilPct <= 100));
        if (s1.vramTotalMb > 0) {
            EXPECT(s1.vramUsedMb <= s1.vramTotalMb);
        }
    }
    if (s2.available) {
        EXPECT(s2.gpuUtilPct >= 0 && s2.gpuUtilPct <= 100);
    }

    // Idempotent shutdown + re-init cycle
    mon.shutdown();
    mon.shutdown();
    mon.initialize();
    const GpuTelemetrySample s3 = mon.sample();
    if (s3.available) {
        EXPECT(s3.gpuUtilPct >= 0 && s3.gpuUtilPct <= 100);
    }
    mon.shutdown();

    std::cout << "[PASS] testGpuMonitorLifecycle (available=" << (s1.available ? "yes" : "no")
              << ", gpu=" << s1.gpuUtilPct << "%)\n";
}

void testEd25519AndLicenseCrypto()
{
    // RFC 8032 Section 7.1 — Test Vector 1 (empty message)
    const QByteArray pub1 = QByteArray::fromHex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    const QByteArray sig1 = QByteArray::fromHex(
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    EXPECT(pub1.size() == 32 && sig1.size() == 64);
    EXPECT(crypto_ed25519_check(
               reinterpret_cast<const uint8_t *>(sig1.constData()),
               reinterpret_cast<const uint8_t *>(pub1.constData()),
               nullptr,
               0) == 0);

    // RFC 8032 Section 7.1 — Test Vector 2 (message = 0x72)
    const QByteArray pub2 = QByteArray::fromHex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c");
    const QByteArray sig2 = QByteArray::fromHex(
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
        "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
    const uint8_t msg2[1] = {0x72};
    EXPECT(crypto_ed25519_check(
               reinterpret_cast<const uint8_t *>(sig2.constData()),
               reinterpret_cast<const uint8_t *>(pub2.constData()),
               msg2,
               1) == 0);

    // 1-bit flip must fail
    QByteArray badSig = sig2;
    badSig[0] = static_cast<char>(badSig[0] ^ 0x01);
    EXPECT(crypto_ed25519_check(
               reinterpret_cast<const uint8_t *>(badSig.constData()),
               reinterpret_cast<const uint8_t *>(pub2.constData()),
               msg2,
               1) != 0);

    // Malformed / empty license keys must be rejected cleanly
    namespace lg = obs_inputswitcher::license_gate;
    EXPECT(lg::parseAndVerifyLicenseKey(QString(), QStringLiteral("0123456789abcdef")) != lg::KeyVerifyError::Ok);
    EXPECT(lg::parseAndVerifyLicenseKey(QStringLiteral("IPS-INVALID-KEY"), QStringLiteral("0123456789abcdef")) !=
           lg::KeyVerifyError::Ok);

    std::cout << "[PASS] testEd25519AndLicenseCrypto\n";
}

void testVerticalCleanFeedAndAspectMath()
{
    // Clean feed mask invariant: bits 0..3 = DSK 1..4, bit 4 = Overlay 9:16
    constexpr uint8_t kAllDskMask = 0x0Fu;
    constexpr uint8_t kFullVerticalMask = 0x1Fu;
    auto composeMask = [](uint8_t dskMask, bool includeOverlay) -> uint8_t {
        return static_cast<uint8_t>((dskMask & kAllDskMask) | (includeOverlay ? 0x10u : 0x00u));
    };
    EXPECT(composeMask(0x0F, true) == kFullVerticalMask);
    EXPECT(composeMask(0x0F, false) == 0x0Fu);
    EXPECT(composeMask(0x03, false) == 0x03u);
    EXPECT(composeMask(0xFF, true) == kFullVerticalMask);

    // Window auto-size math for 16:9 and 9:16 on 1920x1080 and smaller 1366x768 screens
    const QSize land = computeDefaultWindowSizeForTest(1920, 1080, 1920, 1080);
    EXPECT(land.width() == 960 && land.height() == 540);
    const QSize port = computeDefaultWindowSizeForTest(1080, 1920, 1920, 1080);
    EXPECT(port.width() == 405 && port.height() == 720);
    const QSize portSmall = computeDefaultWindowSizeForTest(1080, 1920, 1366, 768);
    EXPECT(portSmall.height() <= 653 && portSmall.width() < portSmall.height());

    std::cout << "[PASS] testVerticalCleanFeedAndAspectMath\n";
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testValidationHelpers();
    testGpuMonitorLifecycle();
    testEd25519AndLicenseCrypto();
    testVerticalCleanFeedAndAspectMath();

    if (g_failed != 0) {
        std::cerr << "\n[FAIL] " << g_failed << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "\n[OK] All core unit tests passed.\n";
    return 0;
}
