#include "config.h"
#include "PyCAPI.h"

#include "PyUsage.h"
#include <langinfo.h>
#include <locale.h>
#include <unistd.h>
#include <wtf/CryptographicallyRandomNumber.h>

namespace JSC::Py {

thread_local const Vector<CString>* variablesToStartWith;
const char* variableNamed(const char* name)
{
    if (!variablesToStartWith)
        return getenv(name);
    size_t index = variablesToStartWith->findIf([&](auto& variable) { return variable.view().starts_with(name + std::string("=")); });
    return index == notFound ? nullptr : variablesToStartWith->at(index).data() + strlen(name) + 1;
}
const char* Config::environment(const char* name) const
{
    const char* value = usesEnvironment ? variableNamed(name) : nullptr;
    return value && *value ? value : nullptr;
}

static void setIfNull(CString& setting, const auto& value) { setting ? void() : void(setting = value); }
static constexpr CString Config::* lastingPaths[] = { &Config::prefix, &Config::execPrefix, &Config::libraryDirectory, &Config::programName, &Config::home, &Config::executable };

// The command line

static bool canColorize(const Config& config, FILE* file)
{
    if (std::string_view setting = config.environment("PYTHON_COLORS") ?: ""; setting == "0" || setting == "1")
        return setting == "1";
    return !getenv("NO_COLOR") && (getenv("FORCE_COLOR") || (strcmp(getenv("TERM") ?: "", "dumb") && isatty(fileno(file))));
}
static Status printHelp(const Config& config, int code, std::initializer_list<const char*> parts = { usageLine, "Try `python -h' for more information.\n" })
{
    FILE* file = code ? stderr : stdout;
    std::string text;
    auto color = [&, isEnabled = canColorize(config, file)](char name) {
        constexpr std::string_view colors = "h1;34 E1;36 e36 L1;36 b1;33 B33 s1;32 S32 P1;35 }0 ";
        if (size_t start = colors.find(name) + 1; isEnabled)
            text.append("\x1b[").append(colors.substr(start, colors.find(' ', start) - start)) += 'm';
    };
    for (const char* c : parts) {
        for (; *c; ++c) {
            if (*c == '#' && c[2] == '{')
                color(c[1]), c += 2;
            else if (*c == '#' && c[1] == 'P')
                color(*++c), text += config.programName.data() ?: config.impliesProgram ? "python3" : config.argv[0].data(), color('}');
            else
                *c == '}' ? color(*c) : text.push_back(*c);
        }
    }
    return { .type = Status::Exit, .exitCode = fputs(text.c_str(), file) < 0 || fflush(file) ? 1 : code };
}

static std::string absolutePath(const std::string& path)
{
    char directory[PATH_MAX];
    return path.starts_with('/') || !getcwd(directory, sizeof(directory)) ? path : path.empty() || path == "." ? directory : std::string(directory) + '/' + path;
}

// The early options are those that decide how the others are read. The list gets the values of -X if they are wanted, or else of -W.
static Status parseCommandLine(Config& config, bool isEarly, Vector<CString>& list)
{
    auto& args = config.argv;
    int printsVersion = 0;
    size_t index = 1;
    auto fail = [&](const char* message, auto option) { return isEarly ? Status { } : (fprintf(stderr, message, option), printHelp(config, 2)); };
    for (bool isDone = false; !isDone && index < args.size() && args[index][0] == '-' && args[index][1];) {
        std::string_view arg = args[index++].view();
        if (arg == "--")
            break;
        for (const char* option = arg == "--help" ? "h" : arg == "--version" ? "V" : arg.data() + 1; char c = *option++;) {
            const char* value = nullptr;
            if (strchr("cmWX", c)) {
                if (!*option && index >= args.size())
                    return fail("Argument expected for the -%c option\n", c);
                value = *option ? std::exchange(option, "") : args[index++].data();
            }
            if (isDone = c == 'c' || c == 'm'; isEarly && c == '-')
                isDone = !*option, index += !strcmp(std::exchange(option, ""), "check-hash-based-pycs");
            if (isEarly != !!strchr("EIX", c))
                continue;
            switch (c) {
            case '-':
                if (std::string_view name = std::exchange(option, ""); (isDone = name.empty()))
                    fputs("Expected long option\n", stderr);
                else if (name == "help-all")
                    return printHelp(config, 0, { usageLine, usageOfOptions, "\n", usageOfEnvironment, "\n", usageOfXOptions });
                else if (name == "help-env" || name == "help-xoptions")
                    return printHelp(config, 0, { name == "help-env" ? usageOfEnvironment : usageOfXOptions });
                else if (name != "check-hash-based-pycs" || index >= args.size())
                    return fail(name != "check-hash-based-pycs" ? "Unknown option: %s\n" : "Argument expected for the %s options\n", arg.data());
                else if (auto& mode = config.checkHashBasedPycs = args[index++]; mode != "always" && mode != "never" && mode != "default")
                    return fail("--check-hash-based-pycs must be one of 'default', 'always', or 'never'\n", 0);
                break;
            case 'c': config.runCommand = config.runCommand.data() ?: std::string(value) + '\n'; break;
            case 'm': setIfNull(config.runModule, value); break;
            case 'W': case 'X': list.append(value); break;
            case 'b': ++config.bytesWarning; break;
            case 'd': ++config.debug; break;
            case 'i': ++config.inspect, ++config.interactive; break;
            case 'I': config.isolated = true; break;
            case 'E': config.usesEnvironment = false; break;
            case 'O': ++config.optimize; break;
            case 'P': config.safePath = true; break;
            case 'B': config.writesBytecode = false; break;
            case 's': config.usesUserSite = false; break;
            case 'S': config.importsSite = false; break;
            case 't': break;
            case 'u': config.buffersStreams = false; break;
            case 'v': ++config.verbose; break;
            case 'x': config.skipFirstLine = true; break;
            case 'h': case '?': return printHelp(config, 0, { usageLine, usageOfOptions });
            case 'V': ++printsVersion; break;
            case 'q': ++config.quiet; break;
            case 'R': config.usesHashSeed = false; break;
            default: return fail("Unknown option: -%c\n", c);
            }
        }
    }
    if (isEarly || printsVersion)
        return isEarly ? Status { } : Status { .type = Status::Exit, .exitCode = printf("Python %s\n", printsVersion > 1 ? versionString() : "3.15.2") < 0 || fflush(stdout) };
    bool runsOther = config.runCommand || config.runModule;
    if (!runsOther && index < args.size() && args[index] != "-")
        setIfNull(config.runFilename, args[index]);
    if (args.removeAt(0, std::min(index - runsOther, args.size())); args.isEmpty())
        args.append("");
    if (runsOther)
        args[0] = config.runCommand ? "-c" : "-m";
    return { };
}

// The environment

static std::optional<int> parseNumber(const char* text)
{
    char* end;
    long result = strtol(text, &end, 10);
    return !*end && std::in_range<int>(result) ? std::optional<int>(result) : std::nullopt;
}

bool isLegacyLocale() { return !strcmp(setlocale(LC_CTYPE, nullptr), "C") || !strcmp(setlocale(LC_CTYPE, nullptr), "POSIX"); }
static constexpr std::string_view targetsOfCoercion[] = { "C.UTF-8", "C.utf8", "UTF-8" };
static bool coerceLocale(bool warns)
{
    auto* target = std::ranges::find_if(targetsOfCoercion, [](auto name) { return setlocale(LC_CTYPE, name.data()) && *nl_langinfo(CODESET); });
    TRY(target != std::end(targetsOfCoercion) && !setenv("LC_CTYPE", target->data(), 1));
    if (warns)
        fprintf(stderr, "Python detected LC_CTYPE=C: LC_CTYPE coerced to %.20s (set another locale or PYTHONCOERCECLOCALE=0 to disable this locale coercion behavior).\n", target->data());
    return setlocale(LC_ALL, ""), true;
}
static void chooseEncodings(Config& config)
{
    const char* ofLocale = config.utf8Mode || !*nl_langinfo(CODESET) ? "utf-8" : nl_langinfo(CODESET);
    setIfNull(config.filesystemEncoding, isDarwin() ? "utf-8" : ofLocale), setIfNull(config.filesystemErrors, "surrogateescape");
    std::string_view encoding = config.environment("PYTHONIOENCODING") ?: "";
    size_t colon = std::min(encoding.find(':'), encoding.size());
    setIfNull(config.stdioEncoding, colon ? encoding.substr(0, colon) : ofLocale);
    setIfNull(config.stdioErrors, colon + 1 < encoding.size() ? encoding.substr(colon + 1)
        : !colon && (config.utf8Mode || isLegacyLocale() || std::ranges::contains(targetsOfCoercion, setlocale(LC_CTYPE, nullptr))) ? "surrogateescape" : "strict");
}

static constexpr char noValue[] = "";
static const char* findXOption(const Vector<CString>& options, std::string_view name)
{
    size_t i = options.findIf([&](auto& option) { return option.view().substr(0, option.view().find('=')) == name; });
    return i == notFound ? nullptr : options[i].length() > name.size() ? options[i].data() + name.size() + 1 : noValue;
}
static Vector<CString> readEarlyOptions(Config& config, bool parsesArgv)
{
    Vector<CString> xOptions;
    if (parsesArgv)
        parseCommandLine(config, true, xOptions);
    config.isolated = std::max(config.isolated, 0);
    config.usesEnvironment = config.isolated ? 0 : std::max(config.usesEnvironment, 0);
    if (config.devMode < 0)
        config.devMode = findXOption(xOptions, "dev") || config.environment("PYTHONDEVMODE");
    config.warnDefaultEncoding = findXOption(xOptions, "warn_default_encoding") || config.environment("PYTHONWARNDEFAULTENCODING");
    return xOptions;
}

// What holds for the whole process, and what is said before there is an interpreter.
static Config& early()
{
    static NeverDestroyed<Config> config;
    return config;
}
static enum { Untouched, Preinitializing, Preinitialized } phase;
const char* stateBeforeRuntime() { return phase == Preinitialized ? "preinitialized" : phase ? "preinitializing" : "unknown"; }
static constexpr int Config::* earlyLayout[] = { &Config::kind, &Config::parsesArgv, &Config::isolated, &Config::usesEnvironment, &Config::configuresLocale, &Config::coercesLocale, &Config::warnsOfLocale,
#if OS(WINDOWS)
    &Config::hasLegacyNames,
#endif
    &Config::utf8Mode, &Config::devMode, &Config::allocator };
static void readGlobalFlags(Config&);
static void writeGlobalFlags(Config&, bool isEarly);
static Status preinitialize(Config config)
{
    if (phase == Preinitialized)
        return { };
    phase = Preinitializing;
    for (Config usual = Config::of(config.kind); auto member : { &Config::parsesArgv, &Config::isolated, &Config::usesEnvironment })
        config.*member = config.*member == -1 ? usual.*member : config.*member;
    readGlobalFlags(config);
    auto xOptions = readEarlyOptions(config, config.parsesArgv);
    if (const char *option = findXOption(xOptions, "utf8"), *text = option == noValue ? "1" : option ?: config.environment("PYTHONUTF8") ?: "1"; config.utf8Mode < 0 && (config.utf8Mode = *text == '1', strcmp(text, "0") && strcmp(text, "1")))
        return { Status::Error, "preconfig_init_utf8_mode", option ? "invalid -X utf8 option value" : "invalid PYTHONUTF8 environment variable value" };
    constexpr std::string_view allocators[] = { "", "default", "debug", "malloc", "malloc_debug", "pymalloc", "pymalloc_debug", "mimalloc", "mimalloc_debug" };
    if (!config.allocator && (config.allocator = std::ranges::find(allocators, config.environment("PYTHONMALLOC") ?: config.devMode ? "debug" : "") - allocators) == std::size(allocators))
        return { Status::Error, "preconfig_init_allocator", "PYTHONMALLOC: unknown allocator" };
    if (!isValidIndex(config.allocator, std::size(allocators)))
        return { Status::Error, "_PyPreConfig_Write", "Unknown PYTHONMALLOC allocator" };
    if (config.allocator && !(config.allocator & 1))
        checkAllocationsOfC();
    std::string_view coercion = config.environment("PYTHONCOERCECLOCALE") ?: "";
    config.warnsOfLocale = config.configuresLocale && (config.warnsOfLocale < 0 ? coercion == "warn" : config.warnsOfLocale);
    if (config.configuresLocale && setlocale(LC_CTYPE, ""); config.coercesLocale < 0 || config.coercesLocale == 1)
        config.coercesLocale = (config.coercesLocale > 0 || coercion != "0") && isLegacyLocale() ? 2 : 0;
    if (!config.configuresLocale || (config.coercesLocale && (*(getenv("LC_ALL") ?: "") || !coerceLocale(config.warnsOfLocale))))
        config.coercesLocale = 0;
    for (auto member : earlyLayout)
        early().*member = config.*member;
    writeGlobalFlags(config, true);
    return phase = Preinitialized, Status { };
}

static Status readEnvironment(Config& config)
{
    Status status;
    auto xOption = [&](std::string_view name) { return findXOption(config.xOptions, name); };
    auto level = [&](const char* name) {
        int value = parseNumber(config.environment(name) ?: "0").value_or(1);
        return value < 0 ? 1 : value;
    };
    // The option overrides the variable.
    auto readSetting = [&](int& setting, const char* variable, const char* option, const auto& parse, const char* where, const char* variableError, const char* optionError) {
        for (auto [text, error] : { std::pair { config.environment(variable), variableError }, { xOption(option), optionError } }) {
            if (text && status)
                setting = TRY_OR(return void(status = { Status::Error, where, error }), parse(text));
        }
    };
    auto readIfOpen = [&](int usual, int& setting, auto... rest) { setting < 0 ? readSetting(setting = usual, rest...) : void(); };
    auto oneOf = [](std::initializer_list<std::pair<std::string_view, int>> choices) {
        return [choices](std::string_view text) {
            auto* found = std::ranges::find(choices, text, &std::pair<std::string_view, int>::first);
            return found == choices.end() ? std::nullopt : std::optional(found->second);
        };
    };
    auto zeroOrOne = [](const char* text) { return text != noValue && isValidIndex(parseNumber(text).value_or(-1), 2) ? parseNumber(text) : std::nullopt; };

    for (auto [setting, name] : { std::pair { &config.debug, "PYTHONDEBUG" }, { &config.verbose, "PYTHONVERBOSE" }, { &config.optimize, "PYTHONOPTIMIZE" } })
        *setting = std::max<int>(*setting, level(name));
    for (auto [setting, name] : { std::pair { &config.writesBytecode, "PYTHONDONTWRITEBYTECODE" }, { &config.usesUserSite, "PYTHONNOUSERSITE" }, { &config.buffersStreams, "PYTHONUNBUFFERED" } })
        *setting *= !level(name);
    for (auto [setting, name] : { std::pair { &config.inspect, "PYTHONINSPECT" }, { &config.dumpsReferences, "PYTHONDUMPREFS" }, { &config.mallocStats, "PYTHONMALLOCSTATS" }, { &config.safePath, "PYTHONSAFEPATH" } })
        *setting = *setting ?: !!config.environment(name);
    config.usesJIT = Options::useJIT() && *(config.environment("PYTHON_JIT") ?: "") != '0';
    if (config.environment("PYTHON_PYMALLOC_HUGEPAGES"))
        config.usesHugePages = !!level("PYTHON_PYMALLOC_HUGEPAGES");
    for (auto [setting, name] : { std::pair { &config.fileOfReferences, "PYTHONDUMPREFSFILE" }, { &config.pythonPath, "PYTHONPATH" }, { &config.platlibdir, "PYTHONPLATLIBDIR" } })
        setIfNull(*setting, config.environment(name));
    if (const char* seed = config.environment("PYTHONHASHSEED"); config.usesHashSeed < 0 && (config.usesHashSeed = seed && strcmp(seed, "random"))) {
        if (char* end; (config.hashSeed = strtoull(seed, &end, 10)) > UINT32_MAX || *end)
            return { Status::Error, "config_init_hash_seed", "PYTHONHASHSEED must be \"random\" or an integer in range [0; 4294967295]" };
    }
    config.hashSeed = config.usesHashSeed ? static_cast<uint32_t>(config.hashSeed) : cryptographicallyRandomNumber<uint64_t>() | 1ULL << 32;
    for (const char* setting : { config.environment("PYTHON_GIL"), xOption("gil") }) {
        if (setting && strcmp(setting, "1"))
            return { Status::Error, "config_read_gil", strcmp(setting, "0") ? "PYTHON_GIL / -X gil must be \"0\" or \"1\"" : "Disabling the GIL is not supported by this build" };
    }
    config.showsReferenceCount |= !!xOption("showrefcount");
    if (config.faultHandler < 0)
        config.faultHandler = config.devMode || xOption("faulthandler") || config.environment("PYTHONFAULTHANDLER");
    config.hasDebugRanges *= !xOption("no_debug_ranges") && !config.environment("PYTHONNODEBUGRANGES");
    readIfOpen(0, config.importTime, "PYTHONPROFILEIMPORTTIME", "importtime", [](const char* text) { return !*text ? 1 : isValidIndex(parseNumber(text).value_or(1), 3) ? std::optional(parseNumber(text).value_or(1)) : std::nullopt; },
        "config_init_import_time", "PYTHONPROFILEIMPORTTIME: numeric values other than 1 and 2 are reserved for future use.", "-X importtime: values other than 1 and 2 are reserved for future use.");
    readIfOpen(-1, config.lazyImportsOption, "PYTHON_LAZY_IMPORTS", "lazy_imports", oneOf({ { "all", 1 }, { "normal", -1 } }), "config_init_lazy_imports",
        "PYTHON_LAZY_IMPORTS: invalid value; expected 'all' or 'normal'", "-X lazy_imports: invalid value; expected 'all' or 'normal'");
    readIfOpen(0, config.tracemalloc, "PYTHONTRACEMALLOC", "tracemalloc", [](const char* text) { return text == noValue ? 1 : parseNumber(text) >= 0 ? parseNumber(text) : std::nullopt; }, "config_init_tracemalloc",
        "PYTHONTRACEMALLOC: invalid number of frames", "-X tracemalloc=NFRAME: invalid number of frames");
    auto isOn = [&](const char* variable, const char* option) { return xOption(option) || parseNumber(config.environment(variable) ?: "0").value_or(0); };
    if (config.perfProfiling < 0)
        config.perfProfiling = isOn("PYTHON_PERF_JIT_SUPPORT", "perf_jit") ? 2 : isOn("PYTHONPERFSUPPORT", "perf");
    if (config.remoteDebug < 0)
        config.remoteDebug = !xOption("disable-remote-debug") && !(config.usesEnvironment && getenv("PYTHON_DISABLE_REMOTE_DEBUG"));
    readIfOpen(4300, config.intMaxStrDigits, "PYTHONINTMAXSTRDIGITS", "int_max_str_digits", [](const char* text) { return text != noValue && (parseNumber(text) >= 640 || parseNumber(text) == 0) ? parseNumber(text) : std::nullopt; },
        "config_init_int_max_str_digits", "PYTHONINTMAXSTRDIGITS: invalid limit; must be >= 640 or 0 for unlimited.", "-X int_max_str_digits: invalid limit; must be >= 640 or 0 for unlimited.");
    constexpr const char* badCount = "-X cpu_count=n option: n is missing or an invalid number, n must be greater than 0";
    readIfOpen(-1, config.cpuCount, "PYTHON_CPU_COUNT", "cpu_count", [](const char* text) { return !strcmp(text, "default") ? -1 : parseNumber(text) > 0 ? parseNumber(text) : std::nullopt; }, "config_init_cpu_count", badCount, badCount);
    if (const char* prefix = xOption("pycache_prefix") ?: config.environment("PYTHONPYCACHEPREFIX"); prefix && *prefix)
        setIfNull(config.pycachePrefix, prefix);
    readSetting(config.threadInheritContext, "PYTHON_THREAD_INHERIT_CONTEXT", "thread_inherit_context", zeroOrOne, "config_init_thread_inherit_context",
        "PYTHON_THREAD_INHERIT_CONTEXT=N: N is missing or invalid", "-X thread_inherit_context=n: n is missing or invalid");
    readSetting(config.contextAwareWarnings, "PYTHON_CONTEXT_AWARE_WARNINGS", "context_aware_warnings", zeroOrOne, "config_init_context_aware_warnings",
        "PYTHON_CONTEXT_AWARE_WARNINGS=N: N is missing or invalid", "-X context_aware_warnings=n: n is missing or invalid");
    readSetting(config.warnsOfPaths, "PYTHON_PATHCONFIG_WARNINGS", "pathconfig_warnings", zeroOrOne, "config_init_pathconfig_warnings",
        "PYTHON_PATHCONFIG_WARNINGS=N: N is missing or invalid", "-X pathconfig_warnings=n: n is missing or invalid");
    readSetting(config.useFrozenModules, "PYTHON_FROZEN_MODULES", "frozen_modules", oneOf({ { "on", 1 }, { "off", 0 }, { "", 1 } }), nullptr,
        "bad value for PYTHON_FROZEN_MODULES (expected \"on\" or \"off\")", "bad value for option -X frozen_modules (expected \"on\" or \"off\")");
    return status;
}

Status Config::read()
{
    if (Status status = preinitialize(*this); !status)
        return status;
    readGlobalFlags(*this);
    if (originalArgv.isEmpty() && (impliesProgram || argv.size() != 1 || argv[0].length()))
        originalArgv = argv;
    for (auto member : { &Config::allocator, &Config::coercesLocale, &Config::configuresLocale, &Config::hasLegacyNames, &Config::utf8Mode, &Config::warnsOfLocale })
        this->*member = early().*member;
    for (auto member : { &Config::isolated, &Config::usesEnvironment, &Config::devMode })
        this->*member = this->*member == -1 ? early().*member : this->*member;
    if (xOptions.appendVector(readEarlyOptions(*this, parsesArgv == 1)); isolated)
        safePath = true, usesUserSite = false;
    Vector<CString> filters;
    if (devMode)
        filters.append("default");
    for (auto option : std::string_view(environment("PYTHONWARNINGS") ?: "") | std::views::split(','))
        option.empty() ? void() : filters.append(std::string_view(option));
    if (Status status; (parsesArgv < 0 || parsesArgv == 1) && !(status = parseCommandLine(*this, false, filters)))
        return status;
    if (runFilename)
        runFilename = absolutePath(runFilename.data());
    if (bytesWarning)
        filters.append(bytesWarning > 1 ? "error::BytesWarning" : "default::BytesWarning");
    filters.appendVector(std::exchange(early().warnOptions, { })), xOptions.appendVector(std::exchange(early().xOptions, { }));
    for (size_t count = 0; auto& filter : filters)
        warnOptions.contains(filter) ? void() : warnOptions.insert(count++, filter);
    if (Status status = readEnvironment(*this); !status)
        return status;
    for (auto member : lastingPaths)
        installsImportlib && !impliesProgram ? setIfNull(this->*member, early().*member) : void();
    isInBuildTree = isInBuildTree > 0 || early().isInBuildTree;
    chooseEncodings(*this);
    if (argv.isEmpty())
        argv.append("");
    setIfNull(checkHashBasedPycs, "default");
    configuresStreams = configuresStreams < 0 ?: configuresStreams, parsesArgv = !!parsesArgv * 2;
    return { };
}

// Paths

static std::string parentOf(const std::string& path) { return path.substr(0, std::max<size_t>(path.rfind('/') + 1, 1) - 1); }
static std::string nameOf(const std::string& path) { return path.substr(path.rfind('/') + 1); }
static std::string joinPath(const std::string& directory, const std::string& name) { return normalizedPath(directory.empty() || name.starts_with('/') ? name : directory + '/' + name); }
static mode_t modeOf(const std::string& path)
{
    struct stat status;
    return (isEmbedded(path.c_str()) ? EmbeddedFile(path.c_str()).stat(status) : stat(path.c_str(), &status)) ? 0 : status.st_mode;
}
static std::string followLinks(std::string path)
{
    char target[PATH_MAX];
    for (ssize count = 0, length; count < 40 && !isCommand(path) && (length = readlink(path.c_str(), target, sizeof(target))) > 0; ++count)
        path = joinPath(parentOf(path), std::string(target, length));
    return path;
}
static std::optional<Vector<std::string>> readLines(const std::string& path)
{
    FILE* file = TRY(fopen(path.c_str(), "rbe"));
    Vector<std::string> lines;
    for (char line[32 * KB]; fgets(line, sizeof(line), file);)
        lines.append(std::string(line, strcspn(line, "\r\n")));
    return fclose(file), lines;
}
static std::optional<std::string> homeIn(const Vector<std::string>& lines)
{
    for (std::string_view line : lines) {
        if (size_t equals = line.find('='); equals != std::string::npos && !strcasecmp(std::string(trimSpaces(line.substr(0, equals))).c_str(), "home"))
            return std::string(trimSpaces(line.substr(equals + 1)));
    }
    return { };
}

// For an embedder that is not started as `python`: the active one or that of the project, if it was made from this implementation.
std::optional<std::string> impliedEnvironment(const Config& config, const char* installation)
{
    auto isOwn = [&](const std::string& environment) { auto home = readLines(environment + "/pyvenv.cfg").and_then(homeIn); return home && (!installation || home == installation + std::string("/bin")); };
    if (const char* active = config.environment("VIRTUAL_ENV"); active && isOwn(active))
        return active;
    for (std::string directory = absolutePath(""); !config.isolated && directory.size() > 1; directory = parentOf(directory)) {
        if (isOwn(directory + "/.venv"))
            return directory + "/.venv";
    }
    return { };
}
static std::string impliedProgram(const Config& config, const char* installation) { return impliedEnvironment(config, installation).transform([](auto path) { return path + "/bin/python"; }).value_or(installation + std::string("/bin/python3.15")); }

void Config::computePaths()
{
    using Path = std::string;
    const char *installation = embedder.installation(), *fixedByC = early().pythonPath;
    if (mountLibrary(installation); impliesProgram)
        originalArgv[0] = installation ? impliedProgram(*this, installation) : embedder.executable();
    auto warn = [&](const Path& text) { warnsOfPaths && fprintf(stderr, "%s\n", text.c_str()); };
    auto either = [](std::string_view first, std::string_view second) { return Path(first.empty() ? second : first); };
    auto isFile = [](const Path& path) { return S_ISREG(modeOf(path)); };
    auto isDirectory = [](const Path& path) { return S_ISDIR(modeOf(path)); };
    auto searchUp = [](Path directory, std::initializer_list<Path> landmarks, mode_t kind = S_IFREG) {
        while (!directory.empty() && std::ranges::none_of(landmarks, [&](auto& name) { return (modeOf(joinPath(directory, name)) & S_IFMT) == kind; }))
            directory = parentOf(directory);
        return directory;
    };
    platlibdir = either(platlibdir.view(), "lib");
    programName = either(either(programName.view(), originalArgv.isEmpty() ? "" : originalArgv[0].view()), "python3");
    Path usual = installation ?: embeddedPrefix, libraryName = platlibdir.data() + Path("/python3.15"), archiveName = platlibdir.data() + Path("/python315.zip"), extensionsName = libraryName + "/lib-dynload";
    Path command = either(executable.view(), programName.view().contains('/') ? absolutePath(normalizedPath(programName.view())) : ""), base { baseExecutable.view() }, real, directory, realDirectory, baseDirectory;
    for (auto entry : std::string_view(getenv("PATH") ?: "") | std::views::split(':')) {
        if (Path candidate; command.empty() && isFile(candidate = joinPath(Path(std::string_view(entry)), programName.data())) && (modeOf(candidate) & 0111))
            command = candidate;
    }
    if (command.empty())
        directory = realDirectory = absolutePath("");
    if (Path launcher = either(getenv("PYTHONEXECUTABLE") ?: "", getenv("__PYVENV_LAUNCHER__") ?: ""); !launcher.empty())
        real = base = std::exchange(command, launcher), directory = parentOf(launcher);
    unsetenv("__PYVENV_LAUNCHER__");
    bool searchesNearby = !fixedByC && !home.length(), hasGivenLibrary = libraryDirectory.length();
    if (searchesNearby && environment("PYTHONHOME"))
        home = environment("PYTHONHOME");

    Path virtualPrefix, own = either(directory, parentOf(command));
    for (Path candidate : { parentOf(own), own }) {
        auto settings = TRY_OR(continue, fixedByC ? std::nullopt : readLines(joinPath(candidate, "pyvenv.cfg")));
        if (auto origin = homeIn(settings); origin && !home.length() && (directory = realDirectory = *origin, base.empty())) {
            if (Path names[] = { nameOf(command), "python3", "python3.15", nameOf(command) }; (base = followLinks(command)) == command)
                base = joinPath(directory, *std::find_if(names, names + 3, [&](auto& name) { return isFile(joinPath(directory, name)); }));
            if (isFile(base) && (baseDirectory = parentOf(base)) != directory && (isFile(baseDirectory + "/pybuilddir.txt") || !searchUp(baseDirectory, { archiveName, libraryName + "/os.py", libraryName + "/os.pyc" }).empty()))
                directory = realDirectory = baseDirectory;
        }
        virtualPrefix = candidate;
        break;
    }
    real = followLinks(either(real, base = either(base, command)));
    if (directory.empty())
        directory = realDirectory = parentOf(real);
    realDirectory = either(realDirectory, parentOf(real));
    // What is near the embedder belongs to others.
    bool isUsual = !installation || directory == usual + "/bin" || (!nameOf(real).starts_with("python") && real == followLinks(usual + "/libexec/python3.15"));

    std::optional<Vector<Path>> fixedByFile;
    for (const Path* candidate : { &command, &real }) {
        if (searchesNearby && !fixedByFile && !candidate->empty() && (candidate == &command || real != command) && (fixedByFile = readLines(*candidate + "._pth")) && candidate->contains('/'))
            home = parentOf(*candidate);
    }
    Path root { prefix.view() }, execRoot { execPrefix.view() }, library { libraryDirectory.view() }, extensions, archive;
    auto build = (searchesNearby && !isUsual && !realDirectory.empty()) || isInBuildTree ? readLines(joinPath(realDirectory, "pybuilddir.txt")) : std::nullopt;
    if (build) {
        Path source = searchUp(realDirectory, { "Lib/os.py" });
        extensions = build->isEmpty() ? realDirectory : joinPath(realDirectory, build->first());
        library = either(library, joinPath(either(source, realDirectory), "Lib")), root = either(root, source), execRoot = either(execRoot, realDirectory), isInBuildTree = true;
    }
    if (fixedByC)
        root = execRoot = "";
    else {
        if (home.length())
            root = home.view().substr(0, home.view().find(':')), execRoot = home.view().substr(home.view().find(':') + 1), library = hasGivenLibrary ? library : "";
        if (root.empty() && !isUsual && !(root = searchUp(directory, { archiveName })).empty() && !hasGivenLibrary)
            library = isDirectory(joinPath(root, libraryName)) ? joinPath(root, libraryName) : "";
        if (root.empty() && !(root = !isUsual ? searchUp(directory, { libraryName + "/os.py", libraryName + "/os.pyc" }) : platlibdir == "lib" ? usual : "").empty())
            library = either(library, joinPath(root, libraryName));
        if (root.empty() && !isFile(joinPath(root = usual, libraryName + "/os.py")))
            warn("Could not find platform independent libraries <prefix>");
        if (execRoot.empty() && !isDirectory(joinPath(execRoot = root, extensionsName))
            && !isDirectory(joinPath(execRoot = either(either(searchUp(baseDirectory, { extensionsName }, S_IFDIR), searchUp(isUsual ? "" : directory, { extensionsName }, S_IFDIR)), usual), extensionsName)))
            warn("Could not find platform dependent libraries <exec_prefix>");
    }
    Path baseRoot = either(basePrefix.view(), root), baseExecRoot = either(baseExecPrefix.view(), execRoot);
    if (!virtualPrefix.empty())
        root = execRoot = virtualPrefix, writeLibraryToDisk();

    bool isFixedByFile = fixedByFile && !fixedByFile->isEmpty();
    if (fixedByC || isFixedByFile || !hasSearchPath)
        searchPath.clear();
    for (auto piece : (fixedByC ?: hasSearchPath || fixedByFile || !usesEnvironment ? "" : pythonPath.view()) | std::views::split(':'))
        searchPath.append(fixedByC ? Path(std::string_view(piece)) : absolutePath(normalizedPath(std::string_view(piece))));
    if (!fixedByC && !hasSearchPath)
        library = either(library, joinPath(baseRoot, libraryName));
    if (!std::exchange(hasSearchPath, true) && !fixedByC && !isFixedByFile) {
        searchPath.appendList<CString>({ (archive = joinPath(build ? usual : baseRoot, archiveName)).c_str(), library.c_str(), (extensions = either(extensions, joinPath(baseExecRoot, extensionsName))).c_str() });
        if (bool hasLibrary = isDirectory(library) || isFile(archive); !hasLibrary || !isDirectory(extensions)) {
            warn(Path("WARN: Could not find the ") + (hasLibrary ? "platform " : "") + "standard library directory! "
                + (home.length() ? "The Python 'home' directory was set to '" + Path(home) + '\'' : hasLibrary ? "sys.exec_prefix is set to " + execRoot : "sys.prefix is set to " + root) + ", is this correct?");
        }
    }
    if (build && virtualPrefix.empty())
        root = either(prefix.view(), usual), execRoot = either(execPrefix.view(), usual);
    if (build)
        baseRoot = either(basePrefix.view(), usual), baseExecRoot = either(baseExecPrefix.view(), usual);
    if (isFixedByFile)
        isolated = safePath = true, usesEnvironment = importsSite = usesUserSite = false;
    for (auto& text : fixedByFile.value_or(Vector<Path> { })) {
        if (Path line { trimSpaces(std::string_view(text).substr(0, text.find('#'))) }; line == "import site")
            importsSite = true;
        else if (line.starts_with("import "))
            warn("unsupported 'import' line in ._pth file");
        else if (!line.empty())
            searchPath.append(joinPath(Path(home.view()), line));
    }
    executable = command.c_str(), baseExecutable = base.c_str(), prefix = root.c_str(), execPrefix = execRoot.c_str(), basePrefix = baseRoot.c_str(), baseExecPrefix = baseExecRoot.c_str(), libraryDirectory = library.c_str();
}

void dumpPathConfig()
{
    ErrorSaver saver;
    auto& config = rt().config;
    auto shown = [](const CString& text) { return text ? format("'%U'", replace(decodeLatin1(encodeASCII(fsDecode(text.view()), "backslashreplace")->span()), STR("'"), STR("\\'"))) : STR("(not set)"); };
    writeToStderr(format("Python path configuration:\n  PYTHONHOME = %U\n  PYTHONPATH = %U\n  program name = %U\n  isolated = %i\n  environment = %i\n  user site = %i\n  safe_path = %i\n  import site = %i\n  is in build tree = %i\n"
        "  stdlib dir = %U\n  sys.path[0] = %U\n", shown(config.home), shown(config.pythonPath), shown(config.programName), config.isolated, config.usesEnvironment, config.usesUserSite, config.safePath, config.importsSite,
        config.isInBuildTree, shown(config.libraryDirectory), shown(config.sysPath0)));
    for (JSString* name : { ID(_base_executable), ID(base_prefix), ID(base_exec_prefix), ID(platlibdir), ID(executable), ID(prefix), ID(exec_prefix) })
        writeToStderr(format(rt().sys->get(name) ? "  sys.%U = %A\n" : "  sys.%U = (not set)\n", name, rt().sys->get(name)));
    TRY_VOID(isList(orNone(rt().sys->get(ID(path)))));
    writeToStderr(STR("  sys.path = [\n"));
    for (JSValue entry : asList(rt().sys->get(ID(path)))->span())
        writeToStderr(format("    %A,\n", entry));
    writeToStderr(STR("  ]\n"));
}

// Options by name

#define FOR_EACH_FLAG(macro) macro(Py_BytesWarningFlag) macro(Py_DebugFlag) macro(Py_DontWriteBytecodeFlag) macro(Py_FrozenFlag) macro(Py_HashRandomizationFlag) macro(Py_IgnoreEnvironmentFlag) macro(Py_InspectFlag) \
    macro(Py_InteractiveFlag) macro(Py_IsolatedFlag) macro(Py_NoSiteFlag) macro(Py_NoUserSiteDirectory) macro(Py_OptimizeFlag) macro(Py_QuietFlag) macro(Py_UTF8Mode) macro(Py_UnbufferedStdioFlag) macro(Py_VerboseFlag) \
    macro(Py_HasFileSystemDefaultEncoding) macro(_Py_HasFileSystemDefaultEncodeErrors)
#define DEFINE(name) VARIABLE(int, name, 0)
FOR_EACH_FLAG(DEFINE)
#undef DEFINE
VARIABLE(const char*, Py_FileSystemDefaultEncoding, "utf-8") VARIABLE(const char*, Py_FileSystemDefaultEncodeErrors, "surrogateescape")

struct Option {
    enum Kind { Int, Unsigned, Bool, Required, Other };
    enum Access { Public, ReadOnly, Hidden, Early /* Of PyPreConfig. */ };
    std::string_view name;
    Variant<int Config::*, uint64_t Config::*, CString Config::*, Vector<CString> Config::*> member;
    Kind kind;
    Access access;
    const char* attribute { nullptr }; // Of sys.
    int flag { -1 }; // In sys.flags.
    int* variable { nullptr };
    bool isNegated { false }; // In these two.
};
using enum Option::Kind;
static std::span<const Option> options()
{
    using enum Option::Access;
    using C = Config;
    // In the order of PyConfig.
    static const Option all[] = { { "_config_init", &C::kind, Int, Hidden }, { "isolated", &C::isolated, Bool, ReadOnly, nullptr, -1, &Py_IsolatedFlag },
        { "use_environment", &C::usesEnvironment, Bool, Public, nullptr, 7, &Py_IgnoreEnvironmentFlag, true }, { "dev_mode", &C::devMode, Bool, ReadOnly }, { "install_signal_handlers", &C::handlesSignals, Bool, ReadOnly },
        { "use_hash_seed", &C::usesHashSeed, Bool, ReadOnly }, { "hash_seed", &C::hashSeed, Other, ReadOnly }, { "faulthandler", &C::faultHandler, Bool, ReadOnly }, { "tracemalloc", &C::tracemalloc, Unsigned, ReadOnly },
        { "perf_profiling", &C::perfProfiling, Unsigned, ReadOnly }, { "remote_debug", &C::remoteDebug, Bool, ReadOnly }, { "import_time", &C::importTime, Unsigned, ReadOnly },
        { "code_debug_ranges", &C::hasDebugRanges, Bool, ReadOnly }, { "show_ref_count", &C::showsReferenceCount, Bool, ReadOnly }, { "dump_refs", &C::dumpsReferences, Bool, ReadOnly },
        { "dump_refs_file", &C::fileOfReferences, Other, ReadOnly }, { "malloc_stats", &C::mallocStats, Bool, ReadOnly }, { "pymalloc_hugepages", &C::usesHugePages, Bool, ReadOnly },
        { "filesystem_encoding", &C::filesystemEncoding, Required, ReadOnly }, { "filesystem_errors", &C::filesystemErrors, Required, ReadOnly }, { "pycache_prefix", &C::pycachePrefix, Other, Public, "pycache_prefix" },
        { "parse_argv", &C::parsesArgv, Bool, ReadOnly }, { "orig_argv", &C::originalArgv, Other, ReadOnly, "orig_argv" }, { "argv", &C::argv, Other, Public, "argv" }, { "xoptions", &C::xOptions, Other, Public, "_xoptions" },
        { "warnoptions", &C::warnOptions, Other, Public, "warnoptions" }, { "site_import", &C::importsSite, Bool, ReadOnly, nullptr, -1, &Py_NoSiteFlag, true },
        { "bytes_warning", &C::bytesWarning, Unsigned, Public, nullptr, 9, &Py_BytesWarningFlag }, { "warn_default_encoding", &C::warnDefaultEncoding, Bool, ReadOnly },
        { "inspect", &C::inspect, Bool, Public, nullptr, 1, &Py_InspectFlag }, { "interactive", &C::interactive, Bool, Public, nullptr, 2, &Py_InteractiveFlag },
        { "optimization_level", &C::optimize, Unsigned, Public, nullptr, 3, &Py_OptimizeFlag }, { "parser_debug", &C::debug, Bool, Public, nullptr, 0, &Py_DebugFlag },
        { "write_bytecode", &C::writesBytecode, Bool, Public, nullptr, 4, &Py_DontWriteBytecodeFlag, true }, { "verbose", &C::verbose, Unsigned, Public, nullptr, 8, &Py_VerboseFlag },
        { "quiet", &C::quiet, Bool, Public, nullptr, 10, &Py_QuietFlag }, { "user_site_directory", &C::usesUserSite, Bool, ReadOnly, nullptr, -1, &Py_NoUserSiteDirectory, true },
        { "configure_c_stdio", &C::configuresStreams, Bool, ReadOnly }, { "buffered_stdio", &C::buffersStreams, Bool, ReadOnly, nullptr, -1, &Py_UnbufferedStdioFlag, true },
        { "stdio_encoding", &C::stdioEncoding, Required, ReadOnly }, { "stdio_errors", &C::stdioErrors, Required, ReadOnly },
#if OS(WINDOWS)
        { "legacy_windows_stdio", &C::hasLegacyStreams, Bool, ReadOnly, nullptr, -1, &Py_LegacyWindowsStdioFlag },
#endif
        { "check_hash_pycs_mode", &C::checkHashBasedPycs, Required, ReadOnly }, { "use_frozen_modules", &C::useFrozenModules, Bool, ReadOnly }, { "safe_path", &C::safePath, Bool, ReadOnly },
        { "int_max_str_digits", &C::intMaxStrDigits, Unsigned, Public, nullptr, 17 }, { "thread_inherit_context", &C::threadInheritContext, Int, ReadOnly },
        { "context_aware_warnings", &C::contextAwareWarnings, Int, ReadOnly },
#if OS(DARWIN)
        { "use_system_logger", &C::usesSystemLogger, Bool, ReadOnly },
#endif
        { "cpu_count", &C::cpuCount, Int, Public }, { "lazy_imports", &C::lazyImportsOption, Int, Public }, { "pathconfig_warnings", &C::warnsOfPaths, Bool, ReadOnly, nullptr, -1, &Py_FrozenFlag, true },
        { "program_name", &C::programName, Required, ReadOnly }, { "pythonpath_env", &C::pythonPath, Other, Hidden }, { "home", &C::home, Other, ReadOnly }, { "platlibdir", &C::platlibdir, Required, Public, "platlibdir" },
        { "module_search_paths_set", &C::hasSearchPath, Bool, Hidden }, { "module_search_paths", &C::searchPath, Other, Public, "path" }, { "stdlib_dir", &C::libraryDirectory, Other, Public, "_stdlib_dir" },
        { "executable", &C::executable, Other, Public, "executable" }, { "base_executable", &C::baseExecutable, Other, Public, "_base_executable" }, { "prefix", &C::prefix, Other, Public, "prefix" },
        { "base_prefix", &C::basePrefix, Other, Public, "base_prefix" }, { "exec_prefix", &C::execPrefix, Other, Public, "exec_prefix" }, { "base_exec_prefix", &C::baseExecPrefix, Other, Public, "base_exec_prefix" },
        { "skip_source_first_line", &C::skipFirstLine, Bool, ReadOnly }, { "run_command", &C::runCommand, Other, ReadOnly }, { "run_module", &C::runModule, Other, ReadOnly },
        { "run_filename", &C::runFilename, Other, ReadOnly }, { "sys_path_0", &C::sysPath0, Other, Hidden }, { "_install_importlib", &C::installsImportlib, Bool, Hidden }, { "_init_main", &C::initializesFully, Bool, Hidden },
        { "_is_python_build", &C::isInBuildTree, Bool, Hidden }, { "allocator", &C::allocator, Int, Early }, { "coerce_c_locale", &C::coercesLocale, Bool, Early }, { "coerce_c_locale_warn", &C::warnsOfLocale, Bool, Early },
        { "configure_locale", &C::configuresLocale, Bool, Early }, { "utf8_mode", &C::utf8Mode, Bool, Early, nullptr, -1, &Py_UTF8Mode },
#if OS(WINDOWS)
        { "legacy_windows_fs_encoding", &C::hasLegacyNames, Bool, Early, nullptr, -1, &Py_LegacyWindowsFSEncodingFlag },
#endif
    };
    return all;
}
static int& numberOf(const Option& option, Config& config = rt().config) { return config.*std::get<int Config::*>(option.member); }
static void readGlobalFlags(Config& config)
{
    for (auto& option : config.kind == Config::Compatible ? options() : options().first(0)) {
        if (option.variable && (numberOf(option, config) == -1 || (option.name == "utf8_mode" && Py_UTF8Mode > 0)))
            numberOf(option, config) = option.isNegated ? !*option.variable : *option.variable;
    }
}
static void writeGlobalFlags(Config& config, bool isEarly)
{
    for (auto& option : options()) {
        if (option.variable && (!isEarly || std::ranges::contains(earlyLayout, std::get<int Config::*>(option.member))))
            *option.variable = option.isNegated ? !numberOf(option, config) : numberOf(option, config);
    }
}
Config Config::of(int kind)
{
    Config result { .kind = kind };
    if (kind != OfCommand)
        result.configuresStreams = result.parsesArgv = result.coercesLocale = result.warnsOfLocale = 0, result.utf8Mode = 1;
    for (auto& option : options())
        kind == Compatible && option.variable && option.name != "utf8_mode" && (numberOf(option, result) = -1);
    if (kind == Isolated) {
        result.usesEnvironment = result.usesUserSite = result.devMode = result.handlesSignals = result.usesHashSeed = result.tracemalloc = result.perfProfiling = result.warnsOfPaths = result.configuresLocale = 0;
        result.isolated = result.safePath = 1, result.intMaxStrDigits = 4300;
    }
    return result;
}
static const Option* findOption(const char* name)
{
    auto found = std::ranges::find_if(options(), [&](auto& option) { return option.name == name && option.access != Option::Hidden; });
    return found == options().end() ? valueError("unknown config option name: %s", name) : &*found;
}
static JSValue initialValueOf(const Option& option)
{
    auto& config = rt().config;
    return switchOn(option.member, [&](int Config::* member) { return option.kind == Bool ? pyBool(!!(config.*member)) : pyInt(config.*member); }, [&](uint64_t Config::*) { return pyInt(config.usesHashSeed * config.hashSeed); },
        [&](CString Config::* member) { return config.*member ? fsDecode((config.*member).view()) : None; }, [&](Vector<CString> Config::* member) -> JSValue {
            PyList* list = newList();
            PyDict* dict = member == &Config::xOptions ? newDict() : nullptr;
            for (auto& item : config.*member) {
                size_t equals = item.view().find('=');
                dict ? dict->set(fsDecode(item.view().substr(0, equals)), equals == std::string::npos ? True : fsDecode(item.view().substr(equals + 1))) : list->append(fsDecode(item.view()));
            }
            return dict ? JSValue(dict) : list;
        });
}

void publishConfig()
{
    auto& config = rt().config;
    for (auto& option : options()) {
        JSValue value = TRY_OR(continue, option.attribute && (config.hasSearchPath || option.name != "module_search_paths") ? initialValueOf(option) : JSValue());
        if (option.name == "stdlib_dir" && !config.libraryDirectory.length())
            rt().sys->set(intern(option.attribute), None);
        else if (!isNone(value) || option.name == "pycache_prefix")
            rt().sys->set(intern(option.attribute), value);
    }
    rt().sys->set(ID(flags), makeFlags()), rt().sys->set(ID(dont_write_bytecode), pyBool(!config.writesBytecode));
    TRY_VOID(isMainInterpreter());
    writeGlobalFlags(config, false), Py_HashRandomizationFlag = !!config.hashSeed;
    for (auto member : lastingPaths)
        config.*member ? void(early().*member = config.*member) : void();
    for (auto member : { &Config::isolated, &Config::usesEnvironment, &Config::devMode, &Config::isInBuildTree })
        early().*member = config.*member;
    early().pythonPath = { }, early().searchPath = config.searchPath, early().originalArgv = config.originalArgv;
    for (FILE* stream : { stdin, stdout, stderr })
        config.configuresStreams && (!config.buffersStreams || (config.interactive && stream != stderr)) && setvbuf(stream, nullptr, config.buffersStreams ? _IOLBF : _IONBF, BUFSIZ);
}
void forgetEarlyConfig(bool forgetsPaths)
{
    if (phase = Untouched; forgetsPaths)
        early() = { };
}
void publishEncodings() { Py_FileSystemDefaultEncoding = strdup(rt().config.filesystemEncoding), Py_FileSystemDefaultEncodeErrors = strdup(rt().config.filesystemErrors); }

PyDict* describeConfig()
{
    PyDict* result = newDict();
    auto set = [&](JSString* group, std::string_view name, JSValue value) { asDict(result->setDefault(group, newDict()))->set(newStr(name), isList(value) ? asList(value)->toTuple() : value); };
    for (auto& option : options()) {
        if (option.access != Option::Early)
            set(ID(config), option.name, initialValueOf(option));
        if (auto* member = std::get_if<int Config::*>(&option.member); member && std::ranges::contains(earlyLayout, *member))
            set(ID(pre_config), option.name, pyInt(early().**member));
    }
#define SET(name) set(ID(global_config), #name, pyInt(name));
    FOR_EACH_FLAG(SET)
    set(ID(global_config), "Py_FileSystemDefaultEncoding", newStr(Py_FileSystemDefaultEncoding));
    set(ID(global_config), "Py_FileSystemDefaultEncodeErrors", newStr(Py_FileSystemDefaultEncodeErrors));
    return result;
}

static bool checkValue(const Option& option, JSValue value)
{
    if (std::holds_alternative<CString Config::*>(option.member))
        return isExactStr(value) || (option.kind != Required && isNone(value)) || typeError(option.kind == Required ? "expected str, got %T" : "expected str or None, got %T", value);
    if (option.name != "xoptions") {
        TRY_KEEPING(givesList(value) || typeError("expected list[str], got %T", value));
        for (ssize i = 0; i < asList(value)->size(); ++i)
            TRY(isStr(asList(value)->at(i)) || typeError("expected str, list item %zd has type %T", i, asList(value)->at(i)));
        return true;
    }
    for (auto [key, item] : *asDict(TRY(isDict(value) ? value : typeError("expected dict[str, str | bool], got %T", value))))
        TRY(!isStr(key) ? typeError("expected str, got dict key type %T", key) : isStr(item) || item.isBoolean() || typeError("expected str or bool, got dict value type %T", key));
    return true;
}
bool setOption(const char* name, JSValue value)
{
    auto& option = *TRY(AUDIT("cpython.PyConfig_Set", newStr(name), value) ? findOption(name) : nullptr);
    if (option.access != Option::Public)
        return valueError("cannot set read-only option %s", name);
    if (option.attribute)
        return checkValue(option, value) && rt().sys->set(intern(option.attribute), value);
    int number = TRY(isInt(value) ? toCInt(value) : typeError("expected int or bool, got %T", value));
    if (number < 0 && option.kind != Int)
        return valueError("value must be >= 0");
    if (option.name == "int_max_str_digits" && number && number < 640)
        return valueError("maxdigits must be >= %d or 0 for unlimited", 640);
    if (option.variable)
        *option.variable = option.isNegated ? !number : number;
    number = option.kind == Bool ? !!number : number;
    JSValue flag = pyInt(option.isNegated ? !number : number);
    TRY(option.flag < 0 || setFlag(option.flag, flag));
    numberOf(option) = number;
    return option.name != "write_bytecode" || rt().sys->set(ID(dont_write_bytecode), flag);
}
EXPORT(PyConfig_Set, setOption)
API(PyConfig_Get)(const char* name) -> JSValue
{
    auto& option = *TRY(findOption(name));
    return option.attribute ? sysAttr(intern(option.attribute)) : option.name == "write_bytecode" ? pyBool(!TRY(isTrue(sysAttr(ID(dont_write_bytecode))))) : initialValueOf(option);
}
API(PyConfig_GetInt)(const char* name, int* result) -> bool
{
    JSValue value = TRY(PyConfig_Get_(name));
    TRY(isInt(value) || typeError("config option %s is not an int", name));
    return *result = TRY_OR(return overflowError("config option %s value does not fit into a C int", name), toCInt(value)), true;
}
API(PyConfig_Names)()
{
    PyList* names = newList();
    for (auto& option : options())
        option.access == Option::Hidden || names->append(newStr(option.name));
    return newFrozenSet(names);
}
Status Status::error(const char* text)
{
    const char* colon = strstr(text ?: "", ": ");
    return { text ? Error : Fine, colon ? strndup(text, colon - text) : nullptr, colon ? colon + 2 : text };
}
void Status::exit() const
{
    if (type == Exit)
        ::exit(exitCode);
    type ? fatalError((function ? function + std::string(": ") + message : message).c_str(), currentRuntime ?: mainRuntime, 1) : fatalError("Py_ExitStatusException: Py_ExitStatusException() must not be called on success");
}
Failure Status::raise() const
{
    if (type != Error || !*(message ?: ""))
        return systemError(type != Error ? "_PyErr_SetFromPyStatus() status is not an error" : "_PyErr_SetFromPyStatus() status has no error message");
    return !strcmp(message, "memory allocation failed") ? memoryError() : function ? runtimeError("%s: %s", function, message) : runtimeError("%s", message);
}
PY_EXPORT Status PyStatus_Ok() { return { }; }
PY_EXPORT Status PyStatus_Error(const char* message) { return { Status::Error, nullptr, message }; }
PY_EXPORT Status PyStatus_NoMemory() { return PyStatus_Error("memory allocation failed"); }
PY_EXPORT Status PyStatus_Exit(int code) { return { .type = Status::Exit, .exitCode = code }; }
PY_EXPORT int PyStatus_IsError(Status status) { return status.type == Status::Error; }
PY_EXPORT int PyStatus_IsExit(Status status) { return status.type == Status::Exit; }
PY_EXPORT int PyStatus_Exception(Status status) { return !!status.type; }
PY_EXPORT void Py_ExitStatusException(Status status) { status.exit(); }
PY_EXPORT void _PyErr_SetFromPyStatus(Status status) { status.raise(); }
EXPORT(_Py_GetConfigsAsDict, describeConfig)
API(Py_GETENV)(const char* name) { return (attachedThread() ? rt().config.usesEnvironment : phase ? early().usesEnvironment : !Py_IgnoreEnvironmentFlag) ? getenv(name) : nullptr; }

// The configuration as C has it

struct WideList {
    std::span<wchar_t*> span() const { return { items, static_cast<size_t>(length) }; }
    void clear() { std::ranges::for_each(span(), [](wchar_t* item) { freeForC(item, RawDomain); }), freeForC(items, RawDomain), *this = { }; }
    bool assign(const auto& source, const auto& convert)
    {
        WideList result { 0, static_cast<wchar_t**>(TRY(allocateZeroedForC(source.size(), sizeof(wchar_t*), RawDomain))) };
        bool success = std::ranges::all_of(source, [&](auto& item) { return !!(result.items[result.length++] = convert(item)); });
        return success ? std::swap(*this, result) : void(), result.clear(), success;
    }
    ssize length;
    wchar_t** items;
};
static wchar_t* duplicate(const wchar_t* text) { return wcscpy(static_cast<wchar_t*>(TRY(allocateZeroedForC(wcslen(text) + 1, sizeof(wchar_t), RawDomain))), text); }
static Status fineIf(bool hadMemory) { return hadMemory ? Status { } : PyStatus_NoMemory(); }
static void forEachField(const void* fields, Config& config, const auto& function)
{
    for (uintptr_t next = std::bit_cast<uintptr_t>(fields); auto& option : options() | std::views::filter([](auto& option) { return option.access != Option::Early; })) {
        switchOn(option.member, [&](auto member) {
            using T = std::remove_reference_t<decltype(config.*member)>;
            using Field = std::conditional_t<std::same_as<T, int>, int, std::conditional_t<std::same_as<T, uint64_t>, unsigned long, std::conditional_t<std::same_as<T, CString>, wchar_t*, WideList>>>;
            next = roundUpToMultipleOf<alignof(Field)>(next) + sizeof(Field);
            function(std::bit_cast<Field*>(next)[-1], config.*member);
        });
    }
}
static Vector<CString> narrow(std::span<wchar_t*> list) { return WTF::map(list, [](wchar_t* item) { return narrow(item); }); }
static Config load(const void* fields)
{
    Config result = Config::of(*static_cast<const int*>(fields));
    forEachField(fields, result, [](auto& field, auto& value) {
        if constexpr (requires { field.span(); })
            value = narrow(field.span());
        else if constexpr (requires { *field; })
            value = narrow(field);
        else
            value = field;
    });
    return result;
}
enum Part { AllFields, IntoFreshMemory, OnlyTexts };
static bool save(Config config, void* fields, Part part = AllFields)
{
    bool success = true;
    config.hashSeed *= config.usesHashSeed > 0;
    forEachField(fields, config, [&](auto& field, auto& value) {
        if (part == IntoFreshMemory)
            field = { };
        if constexpr (requires { field.span(); })
            value.isEmpty() ? field.clear() : void(success &= field.assign(value, widen));
        else if constexpr (requires { *field; })
            freeForC(std::exchange(field, value ? widen(value) : nullptr), RawDomain), success &= field || !value;
        else if (part != OnlyTexts || &value == static_cast<void*>(&config.hasSearchPath))
            field = value;
    });
    return success;
}
static Status preinitialize(Config config, Vector<CString>&& argv) { return config.argv = WTF::move(argv), preinitialize(WTF::move(config)); }
static Status afterPreinitializing(Status status, const auto& function) { return status ? function() : status; }
static Vector<CString> listOfTexts(ssize count, char* const* items) { return WTF::map(std::span(items, count), [](char* item) { return CString(item); }); }
static Status preinitializeFrom(const int* fields, Vector<CString>&& argv)
{
    TRY_OR(return Status::error("_Py_PreInitializeFromPyArgv: preinitialization config is NULL"), fields);
    Config config;
    for (auto member : earlyLayout)
        config.*member = *fields++;
    return preinitialize(config, WTF::move(argv));
}
template<int kind> static void initializeFields(void* fields) { save(Config::of(kind), fields, IntoFreshMemory); }
template<int kind> static void initializeEarlyFields(int* fields) { std::ranges::transform(earlyLayout, fields, [config = Config::of(kind)](auto member) { return config.*member; }); }
EXPORT(_PyConfig_InitCompatConfig, initializeFields<Config::Compatible>) EXPORT(PyConfig_InitPythonConfig, initializeFields<Config::OfCommand>) EXPORT(PyConfig_InitIsolatedConfig, initializeFields<Config::Isolated>)
EXPORT(_PyPreConfig_InitCompatConfig, initializeEarlyFields<Config::Compatible>) EXPORT(PyPreConfig_InitPythonConfig, initializeEarlyFields<Config::OfCommand>)
EXPORT(PyPreConfig_InitIsolatedConfig, initializeEarlyFields<Config::Isolated>)
API(PyConfig_Clear)(void* fields) { save({ }, fields, OnlyTexts); }
API(_Py_GetConfig)()
{
    static thread_local void* fields = calloc(options().size(), sizeof(WideList));
    return save(rt().config, fields), fields;
}
PY_EXPORT Status Py_PreInitialize(const int* fields) { return preinitializeFrom(fields, { }); }
PY_EXPORT Status Py_PreInitializeFromArgs(const int* fields, ssize count, wchar_t** items) { return preinitializeFrom(fields, narrow(std::span(items, count))); }
PY_EXPORT Status Py_PreInitializeFromBytesArgs(const int* fields, ssize count, char** items) { return preinitializeFrom(fields, listOfTexts(count, items)); }
template<typename Character, wchar_t* (*convert)(const Character*)> static Status setText(void* fields, wchar_t** place, const Character* text)
{
    return afterPreinitializing(preinitialize(load(fields)), [&] {
        wchar_t* copy = text ? TRY_OR(return PyStatus_NoMemory(), convert(text)) : nullptr;
        return freeForC(std::exchange(*place, copy), RawDomain), Status { };
    });
}
PY_EXPORT Status PyConfig_SetString(void* fields, wchar_t** place, const wchar_t* text) { return setText<wchar_t, duplicate>(fields, place, text); }
PY_EXPORT Status PyConfig_SetBytesString(void* fields, wchar_t** place, const char* text) { return setText<char, widen>(fields, place, text); }
static Status setArgv(void* fields, Vector<CString>&& narrowed, const auto& items, const auto& convert)
{
    Config config = load(fields);
    Status status = preinitialize(config, WTF::move(narrowed));
    forEachField(fields, config, [&](auto& field, auto& value) {
        if constexpr (requires { field.span(); })
            status && &value == &config.argv && (status = fineIf(field.assign(items, convert)));
    });
    return status;
}
PY_EXPORT Status PyConfig_SetArgv(void* fields, ssize count, wchar_t** items) { return setArgv(fields, narrow(std::span(items, count)), std::span(items, count), duplicate); }
PY_EXPORT Status PyConfig_SetBytesArgv(void* fields, ssize count, char** items) { return setArgv(fields, listOfTexts(count, items), std::span(items, count), widen); }
PY_EXPORT Status PyConfig_SetWideStringList(void* fields, WideList* list, ssize count, wchar_t** items)
{
    return afterPreinitializing(preinitialize(load(fields)), [&] { return fineIf(list->assign(std::span(items, count), duplicate)); });
}
PY_EXPORT Status PyWideStringList_Insert(WideList* list, ssize index, const wchar_t* item)
{
    TRY_OR(return Status::error("PyWideStringList_Insert: PyWideStringList_Insert index must be >= 0"), index >= 0);
    auto* items = static_cast<wchar_t**>(TRY_OR(return PyStatus_NoMemory(), reallocateForC(list->items, (list->length + 1) * sizeof(wchar_t*), RawDomain)));
    (list->items = items)[list->length] = TRY_OR(return PyStatus_NoMemory(), duplicate(item));
    std::rotate(items + std::min(index, list->length), items + list->length, items + list->length + 1);
    return ++list->length, Status { };
}
PY_EXPORT Status PyWideStringList_Append(WideList* list, const wchar_t* item) { return PyWideStringList_Insert(list, list->length, item); }
PY_EXPORT Status PyConfig_Read(void* fields)
{
    return afterPreinitializing(preinitialize(load(fields)), [&] {
        Config config = load(fields);
        Status status = config.read();
        return status ? fineIf(save(config, fields)) : status;
    });
}
PY_EXPORT Status Py_InitializeFromConfig(const void* fields)
{
    return !fields ? Status::error("Py_InitializeFromConfig: initialization config is NULL") : afterPreinitializing(preinitialize(load(fields)), [&] { return initializeFrom(load(fields)); });
}
int runCommandLine(Vector<CString>&&);
API(Py_BytesMain)(int count, char** items) { return runCommandLine(listOfTexts(count, items)); }
API(Py_Main)(int count, wchar_t** items)
{
    if (Status status = preinitialize({ }, narrow(std::span(items, count))); !status)
        status.exit();
    return runCommandLine(narrow(std::span(items, count)));
}

template<CString Config::* member> static wchar_t* lastingPath()
{
    static wchar_t* last;
    return narrow(last) == early().*member ? last : last = early().*member ? widen(early().*member) : nullptr;
}
EXPORT(Py_GetPrefix, lastingPath<&Config::prefix>) EXPORT(Py_GetExecPrefix, lastingPath<&Config::execPrefix>) EXPORT(Py_GetProgramFullPath, lastingPath<&Config::executable>) EXPORT(Py_GetPythonHome, lastingPath<&Config::home>)
EXPORT(Py_GetProgramName, lastingPath<&Config::programName>)
API(Py_GetPath)()
{
    std::string computed;
    for (auto& entry : early().searchPath)
        computed.append(computed.empty() ? "" : ":") += entry.view();
    return early().sysPath0 = early().pythonPath || !early().executable ? early().pythonPath.data() : computed.c_str(), lastingPath<&Config::sysPath0>();
}
API(_PyPathConfig_ClearGlobal)()
{
    for (auto member : lastingPaths)
        early().*member = { };
    early().pythonPath = { }, early().isInBuildTree = false;
}
API(Py_SetPath)(const wchar_t* path) { path ? void((early().prefix = early().execPrefix = "", early().libraryDirectory = early().home.view(), early().pythonPath = narrow(path))) : _PyPathConfig_ClearGlobal_(); }
API(Py_SetPythonHome)(const wchar_t* home) { early().home = narrow(home && *home ? home : nullptr); }
API(Py_SetProgramName)(const wchar_t* name) { early().programName = narrow(name && *name ? name : nullptr); }
API(Py_GetArgcArgv)(int* count, wchar_t*** items)
{
    static WideList list;
    narrow(list.span()) == early().originalArgv || list.assign(early().originalArgv, widen);
    *count = list.length, *items = list.items;
}
static PyList* warnOptions() { return asOrNull<PyList>(orNone(rt().sys->get(ID(warnoptions)))); }
API(PySys_ResetWarnOptions)() { !attachedThread() ? early().warnOptions.clear() : warnOptions() ? void(callMethod(warnOptions(), ID(clear))) : void(); }
API(PySys_HasWarnOptions)() -> int { return warnOptions() && warnOptions()->size(); }
API(PySys_AddWarnOptionUnicode)(JSValue option) { warnOptions() || rt().sys->set(ID(warnoptions), newList()), warnOptions()->append(option); }
API(PySys_AddWarnOption)(const wchar_t* option) { attachedThread() ? PySys_AddWarnOptionUnicode_(TRY_VOID(strFromWide(option, -1))) : early().warnOptions.append(narrow(option)); }
API(PySys_AddXOption)(const wchar_t* option)
{
    if (!attachedThread())
        return early().xOptions.append(narrow(option));
    const wchar_t* equals = wcschr(option, '=');
    isDict(orNone(rt().sys->get(ID(_xoptions)))) || rt().sys->set(ID(_xoptions), newDict());
    setItem(rt().sys->get(ID(_xoptions)), TRY_OR(return clearError(), strFromWide(option, equals ? equals - option : -1)), equals ? TRY_OR(return clearError(), strFromWide(equals + 1, -1)) : True);
}
API(PySys_SetPath)(const wchar_t* path) { rt().sys->set(ID(path), TRY_OR(fatalError("PySys_SetPath: can't create sys.path"), callMethod(strFromWide(path, -1), ID(split), STR(":")))); }

// Its texts are in UTF-8.
struct InitConfig {
    const Option* find(const char* name)
    {
        auto found = std::ranges::find(options(), name, &Option::name);
        return found == options().end() ? nullptr : &*found;
    }
    template<typename T> T* member(const char* name, const char* complaint)
    {
        auto* found = std::get_if<T Config::*>(&TRY(find(name) ?: fail("unknown config option name"))->member);
        return found ? &(config.**found) : fail(complaint);
    }
    Failure fail(const char* message) { return status = { Status::Error, "initconfig_set_error", message }, Failure(); }
    bool check(const char* text) { return !String::fromUTF8(text).isNull() || fail("decoding error"); }
    Config config { Config::of(Config::Isolated) };
    Vector<BuiltinEntry> modules;
    Status status;
    std::string message;
};
API(PyInitConfig_Create)() { return new InitConfig; }
API(PyInitConfig_Free)(InitConfig* self) { delete self; }
API(PyInitConfig_GetError)(InitConfig* self, const char** result) -> int { return !!(*result = self->status.type == Status::Exit ? (self->message = "exit code " + std::to_string(self->status.exitCode)).c_str() : self->status.message); }
API(PyInitConfig_GetExitCode)(InitConfig* self, int* result) -> int { return self->status.type == Status::Exit && (*result = self->status.exitCode, true); }
API(PyInitConfig_HasOption)(InitConfig* self, const char* name) -> int { return !!self->find(name); }
API(PyInitConfig_GetInt)(InitConfig* self, const char* name, int64_t* result) -> bool { return *result = strcmp(name, "hash_seed") ? *TRY(self->member<int>(name, "config option type is not int")) : self->config.hashSeed, true; }
API(PyInitConfig_GetStr)(InitConfig* self, const char* name, char** result) -> bool
{
    auto& text = *TRY(self->member<CString>(name, "config option type is not string"));
    return *result = text ? SYSTEM(strdup)(text) : nullptr, true;
}
API(PyInitConfig_GetStrList)(InitConfig* self, const char* name, size_t* count, char*** result) -> bool
{
    auto& list = *TRY(self->member<Vector<CString>>(name, "config option type is not string list"));
    return std::ranges::transform(list, *result = static_cast<char**>(SYSTEM(calloc)(*count = list.size(), sizeof(char*))), [](auto& item) { return SYSTEM(strdup)(item); }), true;
}
API(PyInitConfig_FreeStrList)(size_t count, char** items) { std::for_each_n(items, count, SYSTEM(free)), SYSTEM(free)(items); }
API(PyInitConfig_SetInt)(InitConfig* self, const char* name, int64_t value) -> bool
{
    if (!strcmp(name, "hash_seed"))
        return std::in_range<unsigned long>(value) ? self->config.hashSeed = value, self->config.usesHashSeed = 1, true : self->fail("config option value is out of unsigned long range");
    int& number = *TRY(self->member<int>(name, "config option type is not int"));
    TRY(self->find(name)->kind == Int ? std::in_range<int>(value) || self->fail("config option value is out of int range") : std::in_range<unsigned>(value) || self->fail("config option value is out of unsigned int range"));
    return number = value, true;
}
API(PyInitConfig_SetStr)(InitConfig* self, const char* name, const char* value) -> bool
{
    auto& text = *TRY(self->member<CString>(name, "config option type is not string"));
    return (value ? self->check(value) : self->find(name)->kind != Required || self->fail("config option string cannot be NULL")) && (text = value, true);
}
API(PyInitConfig_SetStrList)(InitConfig* self, const char* name, size_t count, char** items) -> bool
{
    auto& list = *TRY(self->member<Vector<CString>>(name, "config option type is not strings list"));
    TRY(std::all_of(items, items + count, [&](char* item) { return self->check(item); }));
    return list = listOfTexts(count, items), self->config.hasSearchPath |= &list == &self->config.searchPath, true;
}
API(PyInitConfig_AddModule)(InitConfig* self, const char* name, void* hook) { return self->modules.append({ name, hook }), true; }
API(Py_InitializeFromInitConfig)(InitConfig* self) -> bool
{
    if (self->modules.size())
        addBuiltinModules(self->modules, "PyImport_ExtendInittab");
    TRY(!!(self->status = preinitialize(self->config)));
    Vector<WideList> fields(options().size());
    if (SetForScope decodesUTF8(Py_UTF8Mode, 1); !save(self->config, fields.begin(), IntoFreshMemory))
        return !!(self->status = PyStatus_NoMemory());
    self->status = initializeFrom(load(fields.begin()));
    return PyConfig_Clear_(fields.begin()), !!self->status;
}

#include "PyConfig.inc"

} // namespace JSC::Py
