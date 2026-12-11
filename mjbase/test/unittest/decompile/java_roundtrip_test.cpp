#include <gtest/gtest.h>

#include <fstream>
#include <iterator>

#include "jdk_fixture.hpp"
#include "mjbase/decompile/java.hpp"

namespace {

TEST(MjJavaDecompileTest, RecompilesStructuredControlAndPreservesEffectsOnTheJvm)
{
    const auto jdk = test::jdk::probeJdk();
    if (!jdk.available) GTEST_SKIP() << jdk.reason;

    const auto source = test::getTempOutPath("DecompileGate.java");
    const auto original = source.parent_path() / "decompile-original";
    const auto recovered = source.parent_path() / "decompile-recovered";
    constexpr auto parentSource = "class DecompileParent { final int tag; "
        "DecompileParent(int tag) { this.tag = tag; } }\n";
    {
        std::ofstream file(source);
        ASSERT_TRUE(file);
        file << R"JAVA(
public class DecompileGate extends DecompileParent {
    DecompileGate(int value, String name) { super(value + name.length()); }
    DecompileGate(int value) { this(value * 2, "abc"); }
    static int counter;
    static int tick() { return ++counter; }

    static int sum(int count) {
        int value = 0;
        while (count > 0) {
            if ((count & 1) == 0) value += count;
            else value -= count;
            count--;
        }
        return value;
    }

    static int choose(boolean left) {
        return tick() + (left ? tick() : 3) * 2;
    }

    static int shadowsPackage(int java) { return Integer.valueOf(java).intValue(); }

    static int overloaded(Object value) { return 11; }
    static int overloaded(String value) { return 22; }

    static int postIncrement(int value) { return value++ + value; }

    static long indexedPostIncrement(long[] values, int index) {
        values[index++] += tick();
        return values[index - 1] + index;
    }

    static int divide(int outside, int inside) {
        int previous = 100 / outside;
        try { return previous + 30 / inside; }
        catch (ArithmeticException ex) { return -77; }
    }

    static int catches(int[] array, int divisor) {
        try { return array[0] / divisor; }
        catch (ArithmeticException first) { return 42; }
        catch (RuntimeException second) { return 73; }
    }

    public static void main(String[] args) {
        for (int i = 0; i < 8; ++i) {
            System.out.println(sum(i));
            System.out.println(shadowsPackage(i));
            System.out.println(choose(i % 2 == 0));
            System.out.println(postIncrement(i));
            System.out.println(indexedPostIncrement(new long[]{10L, 20L}, i & 1));
            try { System.out.println(divide(i, i % 2)); }
            catch (ArithmeticException ex) { System.out.println(-99); }
        }
        System.out.println(overloaded((Object) null));
        System.out.println(catches(new int[]{21}, 3));
        System.out.println(catches(new int[]{21}, 0));
        System.out.println(catches(null, 0));
        System.out.println(new DecompileGate(5).tag);
        System.out.println(counter);
    }
}
)JAVA" << parentSource;
    }
    std::string diagnostic;
    std::filesystem::create_directories(original);
    const auto compiled = test::jdk::runBat({test::jdk::q(jdk.javac) + " -g -encoding UTF-8 -d " +
        test::jdk::q(original) + " " + test::jdk::q(source)});
    ASSERT_EQ(compiled.exitCode, 0) << compiled.out;
    std::ifstream file(original / "DecompileGate.class", std::ios::binary);
    ASSERT_TRUE(file);
    const std::vector<ca::u8> bytes{std::istreambuf_iterator<char>(file), {}};
    auto result = mjbase::decompile::decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto output = std::move(result).unwrap();
    const auto java = output.source.to_std_string();
    EXPECT_EQ(output.failedBlocks, 0u) << java;
    const auto begin = java.find("static int sum(int count)");
    const auto end = java.find("static int choose(", begin);
    ASSERT_NE(begin, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    const auto sum = java.substr(begin, end - begin);
    EXPECT_NE(sum.find("while ("), std::string::npos) << sum;
    EXPECT_NE(sum.find("if ("), std::string::npos) << sum;
    EXPECT_EQ(sum.find("$stack"), std::string::npos) << sum;
    EXPECT_EQ(sum.find("$pc"), std::string::npos) << sum;

    {
        std::ofstream file(source);
        ASSERT_TRUE(file);
        file << java << parentSource;
    }
    ASSERT_TRUE(test::jdk::compileJava(jdk, source, recovered, &diagnostic)) << diagnostic << java;
    const auto baseline = test::jdk::runJavaMain(jdk, original, "DecompileGate", {}, {"-Xverify:all"});
    ASSERT_EQ(baseline.exitCode, 0) << baseline.out;
    const auto actual = test::jdk::runJavaMain(jdk, recovered, "DecompileGate", {}, {"-Xverify:all"});
    ASSERT_EQ(actual.exitCode, 0) << actual.out;
    EXPECT_EQ(actual.out, baseline.out);
}

}   // namespace
