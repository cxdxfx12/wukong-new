# WukongFreight (悟空运费结算) — CLAUDE.md

## Project Overview

A Qt6/C++ freight calculation desktop application for courier billing.
Supports multiple couriers (申通/中通/圆通/韵达/顺丰/京东), custom pricing rules
per customer, province-zone price tables, and batch Excel import/export.

- **Language**: C++17
- **Framework**: Qt 6.12.0 (Core, Widgets, Concurrent, Network)
- **Build**: CMake + Ninja + MinGW (GCC 13.1.0)
- **Platform**: Windows x64 (macOS also supported)
- **Excel**: QXlsx 1.4.4 (static library, SAX streaming for large files)
- **Package**: Inno Setup 6 for Windows installer

## Build

```bash
# Configure
cmake .. -G "Ninja" \
  -DCMAKE_PREFIX_PATH=E:/Qt/6.12.0/mingw_64 \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=E:/Qt/Tools/mingw1310_64/bin/g++.exe

# Build main app + license generator
ninja WukongFreight LicenseGenerator

# Package with Qt deps
windeployqt --release --force dist/WukongFreight/悟空结算.exe
windeployqt --release --force dist/LicenseGenerator/LicenseGenerator.exe
```

## Architecture

```
src/
├── main.cpp                    # Entry: auth dialog → MainWindow
├── MainWindow.cpp/.h           # Main UI orchestration
├── Auth/                       # License management (7-day trial, hardware-locked keys)
│   ├── LicenseManager.cpp/.h   # Static generateMachineCode(), validate, trial logic
│   └── LoginDialog.cpp/.h      # Auth UI dialog
├── Calculation/                # Freight computation engine
│   ├── FreightCalculator.cpp/.h  # Single-order calculator (detail + description)
│   ├── SimdCalculator.cpp/.h     # Batch SIMD (AVX2/SSE2) calculator (used by MainWindow)
│   ├── RuleManager.cpp/.h        # Customer rules CRUD, price tables, JSON persistence
│   └── ThreadPool.cpp/.h         # Global QThreadPool singleton
├── DataModel/
│   ├── OrderData.h             # Per-order struct (weight, province, freight result)
│   ├── PriceTable.h            # WeightSegment, PriceRule, PriceIncreaseRule, GlobalRules
│   └── CalculationRule.h/.cpp  # Mode enum, weight matching, calc dispatch, province matching
├── Excel/
│   ├── ExcelEngine.cpp/.h      # Low-level XLSX read/write (SAX + DOM)
│   ├── ExcelImporter.cpp/.h    # Auto-detect column mapping
│   └── ExcelExporter.cpp/.h    # Export results + summary
├── UI/                         # Dialogs and widgets
└── Utils/
    ├── ProvinceUtils.cpp/.h    # Province normalize/standardize/match
    ├── ConfigManager.cpp/.h    # QSettings-backed config
    ├── Logger.cpp/.h           # Simple file logger
    └── ThemeManager.cpp/.h     # Theme switching
tools/
└── LicenseGenerator/main.cpp   # Standalone license key generator (separate exe)
```

## Key Design Decisions

### Two calculation engines (SIMD vs. scalar)
- `SimdCalculator::calculateChunk` is the **active** batch path (called from MainWindow line 1250)
- `FreightCalculator::calculateFreightDetail` is for single-order/queries
- `FreightCalculator::calculateBatch` exists but is **dead code** (never called) — kept for reference
- **Rule**: Both engines must stay in sync. Any change to pricing logic must update both.

### Province matching (3-tier fallback)
- Level 1: Exact match on normalized province name
- Level 2: Substring contains (e.g., "内蒙古" contains "内蒙古")
- Level 3: Two-character prefix match (e.g., "新疆" ↔ "新疆维吾尔")
- Prefer `ProvinceUtils::matches()` or `ProvinceUtils::standardize()` — never reimplement the fallback chain

### Price calculation pipeline
1. `getEffectiveWeight()` — max(actual, volumetric) for all modes
2. `findPriceRule()` — province → WeightSegment
3. Mode-specific calculation (standard / hundred-gram / full-additional)
4. Apply surcharges: activity → temp → province → avg-weight adder
5. Round to 2 decimal places (`std::round(x * 100) / 100`)

### Weight segments (freight bracket model)
```
0-0.5kg: flat firstWeightPrice (no additional)
0.5-1kg: flat firstWeightPrice
1-2kg:   flat firstWeightPrice
2-3kg:   flat firstWeightPrice
3-30kg:  firstWeightPrice + (weight - 3) × additionalPrice
30+kg:   firstWeightPrice + (weight - 3) × additionalPrice  ← firstWeight=3, NOT 30!
```
The `firstWeight = 3.0` override for 30+kg segments in `calculateStandard` is **intentional** — the pricing model uses 3kg as the universal first-weight breakpoint.

## ⚠️ Rules & Pitfalls

### 1. Thread Safety
- **NEVER** access `m_globalRules`, `m_defaultPriceTable`, or any `QList` member from a `QtConcurrent::run` lambda without snapshotting first. These members are writable from the main thread.
- **Pattern**: Before spawning workers, snapshot shared state by value:
  ```cpp
  GlobalRules rulesCopy = m_globalRules;  // deep copy before workers start
  ```
- **NEVER** `emit` a QObject signal from inside `QtConcurrent::run` — the QObject's thread affinity is the main thread. Use `QMetaObject::invokeMethod` with `Qt::QueuedConnection` or use `QAtomicInt` + poll in main thread.

### 2. PriceIncreaseRule: open-ended date ranges
- `isDateInRange()` checks `startTime.isValid() && endTime.isValid()`. This means rules with only a start date (indefinite from that date) are **silently ignored**.
- When creating rules, always set BOTH `startTime` and `endTime`. For indefinite rules, set `endTime` far in the future (e.g., 2099-12-31).

### 3. Enum-to-array dispatch
- `getIncreaseFunc(IncreaseMode mode)` indexes a 3-element array. When deserializing from JSON (`ruleFromJson`), **validate** that the mode integer is 0, 1, or 2 before casting.
- Same applies to `getCalcFunc(Mode mode)`.

### 4. Province normalization
- There are 5 normalize implementations. **Always use `ProvinceUtils::standardize()` for cache keys and comparisons.** It handles suffix-stripping AND alias mapping.
- When adding a new normalization site, delete the inline version and call ProvinceUtils.

### 5. LicenseManager quirks
- `generateMachineCode()` falls back to `"WKFALLBACK"` when no hardware IDs are detected. All VMs/containers in this path get the **same** machine code.
- `saveLicenseToFile()` return value must be checked — silent write failure loses activation across restarts.
- Trial anti-tamper uses QSettings backup. Deleting `license.dat` won't reset trial because QSettings stores the original trial start date.
- Two LicenseGenerator implementations exist: `tools/LicenseGenerator/main.cpp` (correct, actively built) and `src/Auth/LicenseGenerator.cpp` (dead code, has signature length bug, NOT in CMakeLists.txt).

### 6. Floating-point in JSON persistence
- Never compare `double` from `QJsonValue::toDouble()` with `==` or `!=`. Use tolerance: `qFuzzyCompare(d, 1.0)` or `std::abs(d - 1.0) < 1e-9`.

### 7. Default price table
- `initAllPriceTables()` in RuleManager.cpp hardcodes 6 couriers × 34 provinces of pricing. This must be edited + recompiled for price changes.
- If adding a field to `PriceRule`, `CustomerRule`, or `GlobalRules`, update ALL JSON serialize/deserialize functions in RuleManager.cpp's anonymous namespace.

### 8. Cache warming
- `FreightCalculator::buildRuleCache()` is only called from `calculateBatch()`. Single-order paths (`calculateFreight`, `quickCalculate`) get cold caches, triggering O(n) fallback scans.
- When adding a new calculation entry point, call `buildRuleCache()` first.

### 9. Batch size
- `FreightCalculator::calculateBatch` chunks orders at `qMax(1000, total/threads)`. For very large files, memory per chunk is proportional.
- Excel SAX export (`writeExcelFast`) handles multi-sheet output for files > 1,048,575 rows.

### 10. File paths
- Use `ConfigManager::rulesFilePath()` for the canonical rules.json path — not `RuleManager::defaultFilePath()` which has a different fallback.
- All AppData paths should go through a single helper. When `QStandardPaths::AppDataLocation` returns empty, fall back to `QDir::homePath() + "/.WukongFreight"`.

## Version
- App: 1.2.3 (CMakeLists.txt, main.cpp, setup.iss)
- Qt: 6.12.0
- Format: WKF-XXXX-XXXX-XXXX-XXXX-YYMMDD-SHA256[0:32]
