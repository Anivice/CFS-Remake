#ifndef CFS_TEST_FRAMEWORK_H
#define CFS_TEST_FRAMEWORK_H

#include <cstdlib>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace cfs::test
{
    struct TestCase
    {
        const char * name;
        void (*run)();
    };

    inline std::vector<TestCase> & registry()
    {
        static std::vector<TestCase> cases;
        return cases;
    }

    struct Registrar
    {
        Registrar(const char * name, void (*run)()) { registry().push_back({ name, run }); }
    };

    inline int & total_failures()
    {
        static int failures = 0;
        return failures;
    }

    inline void fail(const char * file, const int line, const std::string & message)
    {
        ++total_failures();
        std::cerr << "    " << file << ":" << line << ": " << message << "\n";
    }

    inline int run_all(int argc, char ** argv)
    {
        const std::string filter = argc > 1 ? argv[1] : "";
        int failed_cases = 0;
        int ran = 0;
        for (const auto & test_case : registry())
        {
            if (!filter.empty() && std::string(test_case.name).find(filter) == std::string::npos) {
                continue;
            }
            ++ran;
            const int failures_before = total_failures();
            std::cout << "[ RUN      ] " << test_case.name << std::endl;
            try {
                test_case.run();
            } catch (const std::exception & e) {
                fail(__FILE__, __LINE__, std::string("uncaught exception: ") + e.what());
            } catch (...) {
                fail(__FILE__, __LINE__, "uncaught non-standard exception");
            }
            if (total_failures() == failures_before) {
                std::cout << "[       OK ] " << test_case.name << std::endl;
            } else {
                ++failed_cases;
                std::cout << "[  FAILED  ] " << test_case.name << std::endl;
            }
        }
        std::cout << "\n" << ran << " test(s) ran, " << failed_cases << " failed, "
                  << total_failures() << " check failure(s)\n";
        return failed_cases == 0 && ran != 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
}

#define CFS_TEST(name) \
    static void name(); \
    static ::cfs::test::Registrar cfs_test_registrar_##name(#name, &name); \
    static void name()

#define CFS_CHECK(condition) \
    do { if (!(condition)) ::cfs::test::fail(__FILE__, __LINE__, "CHECK(" #condition ")"); } while (0)

#define CFS_CHECK_EQ(actual, expected) \
    do { \
        const auto & cfs_actual = (actual); \
        const auto & cfs_expected = (expected); \
        if (!(cfs_actual == cfs_expected)) { \
            std::ostringstream cfs_message; \
            cfs_message << "CHECK_EQ(" #actual ", " #expected "): got " << cfs_actual \
                        << ", expected " << cfs_expected; \
            ::cfs::test::fail(__FILE__, __LINE__, cfs_message.str()); \
        } \
    } while (0)

#define CFS_CHECK_THROWS(expression, ExceptionType) \
    do { \
        bool cfs_caught = false; \
        try { (void)(expression); } \
        catch (const ExceptionType &) { cfs_caught = true; } \
        catch (...) { } \
        if (!cfs_caught) { \
            ::cfs::test::fail(__FILE__, __LINE__, "expected " #ExceptionType " from " #expression); \
        } \
    } while (0)

#define CFS_TEST_MAIN() \
    int main(int argc, char ** argv) { return ::cfs::test::run_all(argc, argv); }

#endif // CFS_TEST_FRAMEWORK_H
