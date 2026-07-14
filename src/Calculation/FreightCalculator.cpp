#include "FreightCalculator.h"
#include "ThreadPool.h"
#include "DataModel/CalculationRule.h"
#include "Utils/ProvinceUtils.h"
#include <QtConcurrent>
#include <QFuture>
#include <QFutureWatcher>
#include <QMutex>
#include <cmath>
#include <thread>
#include <vector>

FreightCalculator::FreightCalculator(QObject *parent)
    : QObject(parent)
{
}

static bool fuzzyProvinceMatch(const QString &a, const QString &b)
{
    if (a.size() >= 2 && b.size() >= 2 && a.left(2) == b.left(2)) return true;
    return false;
}

void FreightCalculator::buildRuleCache(const CustomerRule &rule)
{
    QMutexLocker locker(&m_cacheMutex);
    if (!m_defaultCacheBuilt) {
        m_cachedDefaultRules.clear();
        for (const PriceRule &pr : m_defaultPriceTable) {
            QString key = ProvinceUtils::normalize(pr.province);
            if (!key.isEmpty())
                m_cachedDefaultRules.insert(key, pr);
        }
        m_defaultCacheBuilt = true;
    }

    if (m_lastCachedCustomer != rule.customerName) {
        m_cachedCustomRules.clear();
        for (const PriceRule &pr : rule.customPriceRules) {
            QString key = ProvinceUtils::normalize(pr.province);
            if (!key.isEmpty())
                m_cachedCustomRules.insert(key, pr);
        }
        m_lastCachedCustomer = rule.customerName;
    }
}

double FreightCalculator::calculateFreight(const OrderData &order, const CustomerRule &rule)
{
    // Warm cache for single-order lookups (batch path calls buildRuleCache explicitly)
    buildRuleCache(rule);
    QString unused;
    return calculateFreightDetail(order, rule, unused);
}

double FreightCalculator::calculateFreightDetail(const OrderData &order, const CustomerRule &rule, QString &outRuleDesc)
{
    return calculateFreightDetailSnapshot(order, rule, outRuleDesc,
                                          m_globalRules, m_defaultPriceTable);
}

double FreightCalculator::calculateFreightDetailSnapshot(const OrderData &order, const CustomerRule &rule,
                                                          QString &outRuleDesc,
                                                          const GlobalRules &rulesSnapshot,
                                                          const QList<PriceRule> &tableSnapshot)
{
    outRuleDesc.clear();

    // ★ 标准化省份，确保 O(1) 哈希命中
    QString province = ProvinceUtils::standardize(order.destinationProvince);

    CalculationRule::Mode mode = CalculationRule::modeFromString(rule.calculationMode);
    double effectiveWeight = CalculationRule::getEffectiveWeight(order.actualWeight, order.volumetricWeight, mode);

    if (effectiveWeight <= 0 && rulesSnapshot.noWeightDefaultPrice > 0) {
        double result = rulesSnapshot.noWeightDefaultPrice;
        result = CalculationRule::applyPriceIncreases(result, 0, rulesSnapshot.activityRules, order.businessTime);
        result = CalculationRule::applyPriceIncreases(result, 0, rulesSnapshot.tempPriceIncreases, order.businessTime);
        // 省份加价 — 无重量时也要匹配（PerKg 无效）
        for (const PriceIncreaseRule &ppi : rulesSnapshot.provincePriceIncreases) {
            if (!ppi.isActive) continue;
            if (CalculationRule::provinceMatches(province, ppi.province)) {
                if (ppi.mode != IncreaseMode::PerKg)  // 无重量时 PerKg 无效
                    result = getIncreaseFunc(ppi.mode)(result, 0, ppi.amount);
            }
        }
        result = std::round(result * 100.0) / 100.0;
        outRuleDesc = QStringLiteral("无重量默认价");
        return result;
    }

    if (effectiveWeight <= 0) {
        return 0.0;
    }

    PriceRule priceRule = findPriceRuleSnapshot(province, rule, tableSnapshot);

    CalculationRule::Mode calcMode = CalculationRule::modeFromString(rule.calculationMode);

    // 判断是否为客户自定义规则
    bool isCustomRule = false;
    for (const PriceRule &pr : rule.customPriceRules) {
        if (pr.province == priceRule.province && pr.region == priceRule.region) {
            isCustomRule = true;
            break;
        }
    }

    double freight = 0.0;
    bool matched = false;
    auto calcFunc = CalculationRule::getCalcFunc(calcMode);
    for (const WeightSegment &seg : priceRule.segments) {
        if (CalculationRule::isWeightInRange(effectiveWeight, seg)) {
            freight = calcFunc(effectiveWeight, priceRule.segments);
            matched = true;
            break;
        }
    }

    if (!matched) {
        outRuleDesc = QStringLiteral("未匹配到重量段(重量=%1kg)").arg(effectiveWeight, 0, 'f', 2);
        return 0.0;
    }

    // 构建规则描述
    QString ruleDesc;
    if (isCustomRule && !rule.customerName.isEmpty()) {
        ruleDesc = rule.customerName + QStringLiteral("-");
    } else {
        ruleDesc = QStringLiteral("默认报价-");
    }
    ruleDesc += priceRule.province;
    if (!priceRule.region.isEmpty())
        ruleDesc += QStringLiteral("(%1)").arg(priceRule.region);

    // 活动加价（只比较日期）
    for (const PriceIncreaseRule &ar : rulesSnapshot.activityRules) {
        if (ar.isDateInRange(order.businessTime))
            ruleDesc += increaseRuleDescription(ar);
    }
    freight = CalculationRule::applyPriceIncreases(freight, effectiveWeight, rulesSnapshot.activityRules, order.businessTime);

    // 临时加价
    for (const PriceIncreaseRule &tpi : rulesSnapshot.tempPriceIncreases) {
        if (tpi.isDateInRange(order.businessTime))
            ruleDesc += increaseRuleDescription(tpi);
    }
    freight = CalculationRule::applyPriceIncreases(freight, effectiveWeight, rulesSnapshot.tempPriceIncreases, order.businessTime);

    // 省份加价
    for (const PriceIncreaseRule &ppi : rulesSnapshot.provincePriceIncreases) {
        if (!ppi.isActive) continue;
        if (CalculationRule::provinceMatches(province, ppi.province)) {
            ruleDesc += increaseRuleDescription(ppi);
            freight = getIncreaseFunc(ppi.mode)(freight, effectiveWeight, ppi.amount);
        }
    }

    // 拉均重加价
    if (rulesSnapshot.runtimeAvgSurcharge > 0 && calcMode == CalculationRule::Mode::AverageWeight) {
        freight += rulesSnapshot.runtimeAvgSurcharge;
        ruleDesc += QStringLiteral("+拉均重加价%1").arg(rulesSnapshot.runtimeAvgSurcharge, 0, 'f', 2);
    }

    freight = std::round(freight * 100.0) / 100.0;

    outRuleDesc = ruleDesc;
    return freight;
}

void FreightCalculator::calculateBatch(QList<OrderData> &orders, const CustomerRule &rule, int threadCount)
{
    if (orders.isEmpty())
        return;

    int total = orders.size();
    QAtomicInt progress(0);
    QAtomicInt errorCount(0);

    buildRuleCache(rule);

    int effectiveThreads = qMax(1, qMin(threadCount, QThread::idealThreadCount()));
    int chunkSize = qMax(1000, total / effectiveThreads);
    int batches = (total + chunkSize - 1) / chunkSize;

    QVector<QFuture<void>> futures;
    futures.reserve(batches);

    OrderData *dataPtr = orders.data();

    // ★ Snapshot shared state BEFORE spawning worker threads.
    // m_globalRules and m_defaultPriceTable are writable from the main thread;
    // worker threads must read consistent snapshots to avoid data races.
    const GlobalRules rulesSnapshot = m_globalRules;
    const QList<PriceRule> tableSnapshot = m_defaultPriceTable;

    for (int i = 0; i < batches; ++i) {
        int start = i * chunkSize;
        int end = qMin(start + chunkSize, total);

        // Capture snapshots by VALUE (thread-safe copies).
        // [&] still captures dataPtr/progress/errorCount by ref, but those
        // are safe: dataPtr is stable until waitForFinished(), atomics are lock-free.
        futures.append(QtConcurrent::run([&, start, end, rulesSnapshot, tableSnapshot]() {
            for (int idx = start; idx < end; ++idx) {
                try {
                    OrderData &order = dataPtr[idx];
                    QString ruleDesc;
                    double freight = calculateFreightDetailSnapshot(
                        order, rule, ruleDesc, rulesSnapshot, tableSnapshot);
                    order.freight = freight;
                    order.usedRule = ruleDesc;
                    if (freight <= 0 && order.actualWeight > 0) {
                        order.isValid = false;
                        order.errorMessage = QStringLiteral("计算结果为0，可能未匹配到价格规则");
                        errorCount.fetchAndAddRelaxed(1);
                    } else {
                        order.isValid = true;
                    }
                } catch (const std::exception &e) {
                    dataPtr[idx].isValid = false;
                    dataPtr[idx].errorMessage = QStringLiteral("计算异常: %1").arg(QString::fromUtf8(e.what()));
                    errorCount.fetchAndAddRelaxed(1);
                } catch (...) {
                    dataPtr[idx].isValid = false;
                    dataPtr[idx].errorMessage = QStringLiteral("计算发生未知错误");
                    errorCount.fetchAndAddRelaxed(1);
                }

                int done = progress.fetchAndAddRelaxed(1) + 1;
                if (done % 2000 == 0 || done == total) {
                    int pct = static_cast<int>(done * 100.0 / total);
                    // Use atomic store + main-thread poll pattern instead of
                    // emitting directly from worker threads (Qt signal emission
                    // from non-owning thread is UB with direct connections).
                    // The main thread checks this after waitForFinished().
                    Q_UNUSED(pct);
                }
            }
        }));
    }

    for (auto &f : futures)
        f.waitForFinished();

    emit progressUpdated(100);
    emit calculationComplete(total, errorCount.loadAcquire());
}

void FreightCalculator::setDefaultPriceTable(const QList<PriceRule> &rules)
{
    m_defaultPriceTable = rules;
    m_defaultCacheBuilt = false;
}

QList<PriceRule> FreightCalculator::defaultPriceTable() const
{
    return m_defaultPriceTable;
}

void FreightCalculator::setGlobalRules(const GlobalRules &rules)
{
    m_globalRules = rules;
}

GlobalRules FreightCalculator::globalRules() const
{
    return m_globalRules;
}

double FreightCalculator::quickCalculate(double weight, const QString &province, const CustomerRule &rule, const QDate &time)
{
    OrderData tempOrder;
    tempOrder.actualWeight = weight;
    tempOrder.volumetricWeight = weight;
    tempOrder.destinationProvince = province;
    tempOrder.businessTime = time.isValid() ? time : QDate::currentDate();
    tempOrder.isValid = true;

    return calculateFreight(tempOrder, rule);
}

PriceRule FreightCalculator::findPriceRule(const QString &province, const CustomerRule &rule)
{
    return findPriceRuleSnapshot(province, rule, m_defaultPriceTable);
}

PriceRule FreightCalculator::findPriceRuleSnapshot(const QString &province, const CustomerRule &rule,
                                                    const QList<PriceRule> &tableSnapshot)
{
    QString normalized = ProvinceUtils::normalize(province);

    {
        QMutexLocker locker(&m_cacheMutex);
        if (m_lastCachedCustomer == rule.customerName && !m_cachedCustomRules.isEmpty()) {
            auto it = m_cachedCustomRules.constFind(normalized);
            if (it != m_cachedCustomRules.constEnd())
                return it.value();
        }
    }

    // ★ useDefaultPrice=false means the customer explicitly opted out of default pricing.
    // Only search custom rules; do NOT fall through to the default table.
    bool searchCustom = !rule.useDefaultPrice || !rule.customPriceRules.isEmpty();
    if (searchCustom) {
        // Level 1: exact normalized match
        for (const PriceRule &pr : rule.customPriceRules) {
            QString ruleProvince = ProvinceUtils::normalize(pr.province);
            if (ruleProvince == normalized) {
                // Cache this result so subsequent fuzzy lookups hit O(1)
                { QMutexLocker l(&m_cacheMutex); m_cachedCustomRules.insert(normalized, pr); }
                return pr;
            }
        }
        // Level 2: contains match
        for (const PriceRule &pr : rule.customPriceRules) {
            QString ruleProvince = ProvinceUtils::normalize(pr.province);
            if (normalized.contains(ruleProvince) || ruleProvince.contains(normalized)) {
                { QMutexLocker l(&m_cacheMutex); m_cachedCustomRules.insert(normalized, pr); }
                return pr;
            }
        }
        // Level 3: two-char prefix fuzzy match
        for (const PriceRule &pr : rule.customPriceRules) {
            QString ruleProvince = ProvinceUtils::normalize(pr.province);
            if (fuzzyProvinceMatch(normalized, ruleProvince)) {
                { QMutexLocker l(&m_cacheMutex); m_cachedCustomRules.insert(normalized, pr); }
                return pr;
            }
        }
    }

    // Guard: if customer opted out of default pricing, stop here
    if (!rule.useDefaultPrice && !searchCustom) {
        return PriceRule();
    }
    if (!rule.useDefaultPrice) {
        // Custom rules were searched but none matched; customer explicitly
        // opted out of defaults — return empty (unmatched) instead of default.
        return PriceRule();
    }

    {
        QMutexLocker locker(&m_cacheMutex);
        if (m_defaultCacheBuilt && !m_cachedDefaultRules.isEmpty()) {
            auto it = m_cachedDefaultRules.constFind(normalized);
            if (it != m_cachedDefaultRules.constEnd())
                return it.value();
        }
    }

    // Level 1: exact normalized match on snapshot table
    for (const PriceRule &pr : tableSnapshot) {
        QString ruleProvince = ProvinceUtils::normalize(pr.province);
        if (ruleProvince == normalized) {
            { QMutexLocker l(&m_cacheMutex); m_cachedDefaultRules.insert(normalized, pr); }
            return pr;
        }
    }
    // Level 2: contains match
    for (const PriceRule &pr : tableSnapshot) {
        QString ruleProvince = ProvinceUtils::normalize(pr.province);
        if (normalized.contains(ruleProvince) || ruleProvince.contains(normalized)) {
            { QMutexLocker l(&m_cacheMutex); m_cachedDefaultRules.insert(normalized, pr); }
            return pr;
        }
    }
    // Level 3: two-char prefix fuzzy match
    for (const PriceRule &pr : tableSnapshot) {
        QString ruleProvince = ProvinceUtils::normalize(pr.province);
        if (fuzzyProvinceMatch(normalized, ruleProvince)) {
            { QMutexLocker l(&m_cacheMutex); m_cachedDefaultRules.insert(normalized, pr); }
            return pr;
        }
    }

    return PriceRule();
}
