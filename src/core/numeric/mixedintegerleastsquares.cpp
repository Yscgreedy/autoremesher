/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/MixedIntegerLeastSquares>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace AutoRemesher {
namespace {
    const size_t noIndex = std::numeric_limits<size_t>::max();
    const double dropTolerance = 1e-10;
}

// Rows of coefficients, appended one run at a time into a handful of chunks.
// A row never spans two chunks, so a row is always one contiguous run and the
// RowView that names it stays valid until the store is released, whatever else
// is appended afterwards.  The layout it replaces held one heap block per row:
// a 150k-target cover builds about 1.8 million rows of two to six coefficients,
// where the block header and its rounding to an allocator size class outweigh
// the payload.  One doubling array instead would hold its old and its new copy
// together at every growth step, which is a taller spike than the flat layout
// saves, so a chunk that fills simply starts another.
struct MixedIntegerLeastSquares::CoefficientStore {
    static constexpr size_t firstChunkEntries = size_t { 1 } << 14;
    static constexpr size_t largestChunkEntries = size_t { 1 } << 20;

    RowView append(const Coeff* source, size_t count)
    {
        if (0 == count)
            return RowView();
        if (m_used + count > m_capacity) {
            const size_t entries = std::max(count,
                std::min(largestChunkEntries, std::max(firstChunkEntries, m_total)));
            m_chunks.push_back(std::unique_ptr<Coeff[]>(new Coeff[entries]));
            m_used = 0;
            m_capacity = entries;
        }
        Coeff* target = m_chunks.back().get() + m_used;
        std::copy(source, source + count, target);
        m_used += count;
        m_total += count;
        return RowView { target, count };
    }

    RowView append(const std::vector<Coeff>& row)
    {
        return append(row.data(), row.size());
    }

    size_t size() const
    {
        return m_total;
    }

private:
    std::vector<std::unique_ptr<Coeff[]>> m_chunks;
    size_t m_used = 0;
    size_t m_capacity = 0;
    size_t m_total = 0;
};

MixedIntegerLeastSquares::MixedIntegerLeastSquares(size_t size)
    : m_size(size)
    , m_pass(0)
    , m_kernelSize(0)
    , m_m0(size)
    , m_period(size, 0)
    , m_initialPeriod(size, 0)
    , m_energyStore(std::make_unique<CoefficientStore>())
    , m_reducedEnergyStore(std::make_unique<CoefficientStore>())
    , m_kernelStore(std::make_unique<CoefficientStore>())
{
    for (size_t i = 0; i < size; ++i)
        m_m0[i] = i;
}

MixedIntegerLeastSquares::~MixedIntegerLeastSquares() = default;

void MixedIntegerLeastSquares::normalize(std::vector<Coeff>* row)
{
    std::sort(row->begin(), row->end(), [](const Coeff& a, const Coeff& b) { return a.index < b.index; });
    size_t out = 0;
    for (size_t i = 0; i < row->size();) {
        size_t j = i + 1;
        double a = (*row)[i].a;
        while (j < row->size() && (*row)[j].index == (*row)[i].index)
            a += (*row)[j++].a;
        if (std::fabs(a) > dropTolerance)
            (*row)[out++] = { (*row)[i].index, a };
        i = j;
    }
    row->resize(out);
}

void MixedIntegerLeastSquares::add(std::vector<Coeff>* row, size_t index, double a)
{
    if (std::fabs(a) < 1e-14)
        return;
    auto it = std::lower_bound(row->begin(), row->end(), index, [](const Coeff& c, size_t i) { return c.index < i; });
    if (it != row->end() && it->index == index) {
        it->a += a;
        if (std::fabs(it->a) < dropTolerance)
            row->erase(it);
    } else
        row->insert(it, { index, a });
}

void MixedIntegerLeastSquares::axpy(std::vector<Coeff>* row, RowView source, double factor)
{
    if (source.empty() || 0.0 == factor)
        return;
    m_merged.clear();
    m_merged.reserve(row->size() + source.count);
    size_t i = 0, j = 0;
    while (i < row->size() && j < source.count) {
        if ((*row)[i].index < source.entries[j].index) {
            m_merged.push_back((*row)[i++]);
        } else if (source.entries[j].index < (*row)[i].index) {
            const double a = factor * source.entries[j].a;
            if (std::fabs(a) >= 1e-14)
                m_merged.push_back({ source.entries[j].index, a });
            ++j;
        } else {
            const double contribution = factor * source.entries[j].a;
            const double a = (*row)[i].a + contribution;
            if (std::fabs(contribution) < 1e-14)
                m_merged.push_back((*row)[i]);
            else if (std::fabs(a) >= dropTolerance)
                m_merged.push_back({ (*row)[i].index, a });
            ++i;
            ++j;
        }
    }
    while (i < row->size())
        m_merged.push_back((*row)[i++]);
    while (j < source.count) {
        const double a = factor * source.entries[j].a;
        if (std::fabs(a) >= 1e-14)
            m_merged.push_back({ source.entries[j].index, a });
        ++j;
    }
    row->swap(m_merged);
}

std::vector<MixedIntegerLeastSquares::Coeff> MixedIntegerLeastSquares::multiply(const std::vector<Coeff>& row, const SparseMatrix& m) const
{
    if (m_scatter.size() < m.rows.size())
        m_scatter.assign(m.rows.size(), 0.0);
    m_touched.clear();
    for (const Coeff& c : row) {
        if (c.index >= m.rows.size())
            continue;
        for (const Coeff& b : m.rows[c.index]) {
            if (0.0 == m_scatter[b.index])
                m_touched.push_back(b.index);
            m_scatter[b.index] += c.a * b.a;
        }
    }
    std::sort(m_touched.begin(), m_touched.end());
    std::vector<Coeff> out;
    out.reserve(m_touched.size());
    for (size_t index : m_touched) {
        const double a = m_scatter[index];
        m_scatter[index] = 0.0;
        if (std::fabs(a) > dropTolerance)
            out.push_back({ index, a });
    }
    return out;
}

void MixedIntegerLeastSquares::setVariablePeriod(size_t variable, int period)
{
    if (variable < m_period.size()) {
        m_period[variable] = std::max(0, period);
        m_initialPeriod[variable] = std::max(0, period);
    }
}

void MixedIntegerLeastSquares::recordConstraint()
{
    normalize(&m_constraintScratch);
    if (m_constraintScratch.empty())
        return;
    if (1 == m_constraintScratch.size())
        m_singleTermConstraints.push_back(m_constraintRanges.size());
    else
        m_multiTermConstraints.push_back(m_constraintRanges.size());
    m_constraintRanges.push_back({ m_constraintData.size(), m_constraintScratch.size() });
    m_constraintData.insert(m_constraintData.end(), m_constraintScratch.begin(), m_constraintScratch.end());
}

void MixedIntegerLeastSquares::addConstraint(const std::vector<std::pair<size_t, double>>& row)
{
    m_constraintScratch.clear();
    for (const auto& [varIndex, coeff] : row)
        if (varIndex < m_size && coeff != 0.0)
            m_constraintScratch.push_back({ varIndex, coeff });
    recordConstraint();
}

void MixedIntegerLeastSquares::addConstraint(size_t a, double ca)
{
    m_constraintScratch.clear();
    if (a < m_size && 0.0 != ca)
        m_constraintScratch.push_back({ a, ca });
    recordConstraint();
}

void MixedIntegerLeastSquares::addConstraint(size_t a, double ca, size_t b, double cb)
{
    m_constraintScratch.clear();
    if (a < m_size && 0.0 != ca)
        m_constraintScratch.push_back({ a, ca });
    if (b < m_size && 0.0 != cb)
        m_constraintScratch.push_back({ b, cb });
    recordConstraint();
}

void MixedIntegerLeastSquares::addConstraint(size_t a, double ca, size_t b, double cb, size_t c, double cc)
{
    m_constraintScratch.clear();
    if (a < m_size && 0.0 != ca)
        m_constraintScratch.push_back({ a, ca });
    if (b < m_size && 0.0 != cb)
        m_constraintScratch.push_back({ b, cb });
    if (c < m_size && 0.0 != cc)
        m_constraintScratch.push_back({ c, cc });
    recordConstraint();
}

const std::vector<MixedIntegerLeastSquares::Coeff>& MixedIntegerLeastSquares::recordedConstraint(size_t index) const
{
    const auto& range = m_constraintRanges[index];
    m_rowScratch.assign(m_constraintData.begin() + range.first,
        m_constraintData.begin() + range.first + range.second);
    return m_rowScratch;
}

void MixedIntegerLeastSquares::finalizeConstraints()
{
    if (m_pass != 0)
        return;
    for (size_t index : m_singleTermConstraints)
        processConstraint(recordedConstraint(index));
    endPass(0);
    for (size_t index : m_multiTermConstraints)
        processConstraint(recordedConstraint(index));
    endPass(1);
    for (size_t index = 0; index < m_constraintRanges.size(); ++index)
        processConstraint(recordedConstraint(index));
    endPass(2);
    for (size_t index = 0; index < m_constraintRanges.size(); ++index)
        processConstraint(recordedConstraint(index));
    endPass(3);

    buildKernel();

    m_reducedEnergy.clear();
    m_reducedEnergy.reserve(m_energy.size());
    m_baseReducedRhs.clear();
    m_baseReducedRhs.reserve(m_energy.size());
    m_baseReducedWeight.clear();
    m_baseReducedWeight.reserve(m_energy.size());
    for (const Row& energy : m_energy) {
        Row reducedEnergy;
        reducedEnergy.rhs = energy.rhs;
        reducedEnergy.weight = energy.weight;
        reducedEnergy.group = energy.group;
        m_rowBuild.clear();
        for (const Coeff& coefficient : energy.coefficients)
            axpy(&m_rowBuild, kernelLine(coefficient.index), coefficient.a);
        if (!m_rowBuild.empty()) {
            m_baseReducedRhs.push_back(reducedEnergy.rhs);
            m_baseReducedWeight.push_back(reducedEnergy.weight);
            reducedEnergy.coefficients = m_reducedEnergyStore->append(m_rowBuild);
            m_reducedEnergy.push_back(reducedEnergy);
        }
    }
    // The original rows are dead the moment their reduced form exists, and the
    // 1.8 million of them are the tallest part of this stage: release the run
    // and its rows together instead of waiting for the solver to finish.
    m_energy.clear();
    m_energy.shrink_to_fit();
    m_energyStore.reset();
    std::vector<Coeff>().swap(m_rowBuild);
    std::vector<Coeff>().swap(m_pendingConstraint);
    std::vector<Coeff>().swap(m_constraintData);
    std::vector<std::pair<size_t, size_t>>().swap(m_constraintRanges);
    std::vector<Coeff>().swap(m_constraintScratch);
    std::vector<size_t>().swap(m_singleTermConstraints);
    std::vector<size_t>().swap(m_multiTermConstraints);
    std::vector<Coeff>().swap(m_rowScratch);
    std::vector<size_t>().swap(m_m0);
    std::vector<Coeff>().swap(m_m1);
    std::vector<std::vector<Coeff>>().swap(m_m2.rows);
    std::vector<std::vector<Coeff>>().swap(m_m2t.rows);
    std::vector<double>().swap(m_scatter);
    std::vector<size_t>().swap(m_touched);
    std::vector<Coeff>().swap(m_merged);
}

void MixedIntegerLeastSquares::buildKernel()
{
    m_kernel.rows.clear();
    m_kernel.rows.resize(m_size);
    m_kernelStore = std::make_unique<CoefficientStore>();
    std::vector<Coeff> scratch;
    for (size_t i = 0; i < m_size; ++i) {
        line(i, &scratch);
        m_kernel.rows[i] = m_kernelStore->append(scratch);
    }
    m_kernelBuilt = true;
}

MixedIntegerLeastSquares::RowView MixedIntegerLeastSquares::kernelLine(size_t i) const
{
    if (!m_kernelBuilt || i >= m_kernel.rows.size())
        return RowView();
    return m_kernel.rows[i];
}

void MixedIntegerLeastSquares::beginConstraint() { m_pendingConstraint.clear(); }

void MixedIntegerLeastSquares::addConstraintCoefficient(size_t variable, double coefficient)
{
    if (variable < m_size && coefficient != 0.0)
        m_pendingConstraint.push_back({ variable, coefficient });
}

bool MixedIntegerLeastSquares::endConstraint()
{
    normalize(&m_pendingConstraint);
    return processConstraint(m_pendingConstraint);
}

std::vector<MixedIntegerLeastSquares::Coeff> MixedIntegerLeastSquares::throughM0(const std::vector<Coeff>& r) const
{
    std::vector<Coeff> out;
    out.reserve(r.size());
    for (const Coeff& c : r)
        if (m_m0[c.index] != noIndex)
            out.push_back({ m_m0[c.index], c.a });
    return out;
}

std::vector<MixedIntegerLeastSquares::Coeff> MixedIntegerLeastSquares::throughM1(const std::vector<Coeff>& r) const
{
    std::vector<Coeff> out;
    out.reserve(r.size());
    for (const Coeff& c : r)
        out.push_back({ m_m1[c.index].index, c.a * m_m1[c.index].a });
    normalize(&out);
    return out;
}

void MixedIntegerLeastSquares::finalizeM0()
{
    size_t n = 0;
    for (size_t i = 0; i < m_m0.size(); ++i)
        if (m_m0[i] != noIndex) {
            m_period[n] = m_period[i];
            m_m0[i] = n++;
        }
    m_period.resize(n);
    m_m1.resize(n);
    for (size_t i = 0; i < n; ++i)
        m_m1[i] = { i, 1.0 };
}

void MixedIntegerLeastSquares::finalizeM1()
{
    for (size_t i = 0; i < m_m1.size(); ++i)
        while (m_m1[i].index != m_m1[m_m1[i].index].index) {
            m_m1[i].a *= m_m1[m_m1[i].index].a;
            m_m1[i].index = m_m1[m_m1[i].index].index;
        }
    size_t n = 0;
    std::vector<size_t> group(m_m1.size(), noIndex);
    for (size_t i = 0; i < m_m1.size(); ++i)
        if (m_m1[i].index == i)
            group[i] = n++;
    std::vector<int> period(n, 0);
    for (size_t i = 0; i < m_m1.size(); ++i) {
        size_t root = m_m1[i].index;
        size_t g = group[root];
        period[g] = std::max(period[g], m_period[root]);
        m_m1[i].index = g;
    }
    m_period.swap(period);
    m_m2.rows.resize(n);
    m_m2t.rows.resize(n);
    for (size_t i = 0; i < n; ++i) {
        m_m2.rows[i].push_back({ i, 1 });
        m_m2t.rows[i].push_back({ i, 1 });
    }
}

void MixedIntegerLeastSquares::finalizeM2()
{
    m_kernelSize = m_m2.rows.size();
    m_period.resize(m_kernelSize);
}

void MixedIntegerLeastSquares::applyRemoveColumn(const std::vector<Coeff>& row, size_t remove)
{
    const Coeff pivot = row[remove];
    std::vector<Coeff> replacement;
    replacement.reserve(row.size());
    for (size_t i = 0; i < row.size(); ++i)
        if (i != remove)
            replacement.push_back({ row[i].index, -row[i].a / pivot.a });
    const size_t zero = pivot.index;
    std::vector<Coeff> difference = replacement;
    add(&difference, zero, -1.0);
    const std::vector<Coeff> column = m_m2t.rows[zero];
    for (const Coeff& d : difference)
        axpy(&m_m2t.rows[d.index], RowView { column.data(), column.size() }, d.a);
    for (const Coeff& source : column)
        axpy(&m_m2.rows[source.index], RowView { difference.data(), difference.size() }, source.a);
}

bool MixedIntegerLeastSquares::processConstraint(const std::vector<Coeff>& row)
{
    if (m_pass == 0) {
        if (row.size() == 1 && row[0].a != 0.0)
            m_m0[row[0].index] = noIndex;
        return true;
    }
    const std::vector<Coeff> r0 = throughM0(row);
    const std::vector<Coeff> r1 = throughM1(r0);
    if (r1.empty())
        return true;
    if (m_pass == 1) {
        if (r1.size() == 2 && std::fabs(std::fabs(r1[0].a) - 1.0) < 1e-10 && std::fabs(std::fabs(r1[1].a) - 1.0) < 1e-10) {
            const Coeff a = { r1[0].index, 1.0 };
            const Coeff b = { r1[1].index, -r1[0].a / r1[1].a };
            Coeff roots[2] = { a, b };
            for (Coeff& x : roots)
                while (x.index != m_m1[x.index].index) {
                    x.a *= m_m1[x.index].a;
                    x.index = m_m1[x.index].index;
                }
            if (m_period[roots[0].index] < m_period[roots[1].index])
                m_m1[roots[0].index] = { roots[1].index, roots[1].a * roots[0].a };
            else
                m_m1[roots[1].index] = { roots[0].index, roots[1].a * roots[0].a };
        }
        return true;
    }
    const std::vector<Coeff> r2 = multiply(r1, m_m2);
    if (r2.empty())
        return true;
    if (m_pass == 2) {
        size_t remove = 0;
        for (size_t i = 1; i < r2.size(); ++i)
            if (double(m_period[r2[i].index]) * std::fabs(r2[i].a) < double(m_period[r2[remove].index]) * std::fabs(r2[remove].a))
                remove = i;
        applyRemoveColumn(r2, remove);
        return true;
    }
    return false;
}

void MixedIntegerLeastSquares::endPass(size_t pass)
{
    if (pass != m_pass)
        return;
    if (m_pass == 0)
        finalizeM0();
    else if (m_pass == 1)
        finalizeM1();
    else if (m_pass == 2)
        finalizeM2();
    ++m_pass;
}

void MixedIntegerLeastSquares::clearEnergy()
{
    // The rows and the run behind them go together: a rebuild of the cover
    // starts from an empty store rather than an emptied one.
    m_energy.clear();
    m_energyStore = std::make_unique<CoefficientStore>();
}

void MixedIntegerLeastSquares::addEnergy(const std::vector<std::pair<size_t, double>>& c, double rhs, double weight, size_t group)
{
    if (weight <= 0)
        return;
    Row row;
    row.rhs = rhs;
    row.weight = weight;
    row.group = group;
    m_rowBuild.clear();
    m_rowBuild.reserve(c.size());
    for (const auto& [varIndex, coeff] : c)
        if (varIndex < m_size && coeff != 0)
            m_rowBuild.push_back({ varIndex, coeff });
    normalize(&m_rowBuild);
    if (!m_rowBuild.empty()) {
        row.coefficients = m_energyStore->append(m_rowBuild);
        m_energy.push_back(row);
    }
}

void MixedIntegerLeastSquares::addEnergy(size_t a, double ca, size_t b, double cb, double rhs, double weight, size_t group)
{
    if (weight <= 0)
        return;
    Row row;
    row.rhs = rhs;
    row.weight = weight;
    row.group = group;
    m_rowBuild.clear();
    m_rowBuild.reserve(2);
    if (a < m_size && 0.0 != ca)
        m_rowBuild.push_back({ a, ca });
    if (b < m_size && 0.0 != cb)
        m_rowBuild.push_back({ b, cb });
    normalize(&m_rowBuild);
    if (!m_rowBuild.empty()) {
        row.coefficients = m_energyStore->append(m_rowBuild);
        m_energy.push_back(row);
    }
}

void MixedIntegerLeastSquares::resetWithEnergyScale(double rhsScale)
{
    resetWithGroupWeightsAndScale(nullptr, rhsScale);
}

void MixedIntegerLeastSquares::resetWithGroupWeightsAndScale(
    const std::vector<double>* groupWeights, double rhsScale)
{
    m_values.clear();
    m_fixed.clear();
    bool weightsChanged = false;
    const size_t count = std::min(m_reducedEnergy.size(), m_baseReducedRhs.size());
    for (size_t i = 0; i < count; ++i) {
        const double scaledRhs = m_baseReducedRhs[i] * rhsScale;
        m_reducedEnergy[i].rhs = scaledRhs;
        if (nullptr != groupWeights && i < m_baseReducedWeight.size()
            && m_reducedEnergy[i].group < groupWeights->size()) {
            const double scaledWeight = m_baseReducedWeight[i]
                * std::max(1e-12, (*groupWeights)[m_reducedEnergy[i].group]);
            if (std::fabs(scaledWeight - m_reducedEnergy[i].weight)
                > 1e-15 * std::max(1.0, m_reducedEnergy[i].weight)) {
                m_reducedEnergy[i].weight = scaledWeight;
                weightsChanged = true;
            }
        }
    }
    if (weightsChanged) {
        m_system.reset();
    } else if (nullptr != m_system) {
        m_system->clearConstraints();
        for (size_t i = 0; i < count; ++i)
            m_system->setEnergyRightHandSide(i, m_reducedEnergy[i].rhs);
    }
}

MixedIntegerLeastSquares::IntegerSnapshot MixedIntegerLeastSquares::captureSnapshot() const
{
    IntegerSnapshot snapshot;
    snapshot.values = m_values;
    snapshot.fixed = m_fixed;
    return snapshot;
}

void MixedIntegerLeastSquares::restoreSnapshot(const IntegerSnapshot& snapshot, double rhsScale)
{
    if (!snapshot.valid() || snapshot.values.size() != m_kernelSize)
        return;
    m_values = snapshot.values;
    m_fixed = snapshot.fixed;
    const size_t count = m_reducedEnergy.size();
    if (m_baseReducedRhs.size() == count) {
        for (size_t i = 0; i < count; ++i)
            m_reducedEnergy[i].rhs = m_baseReducedRhs[i] * rhsScale;
    }
}

void MixedIntegerLeastSquares::releaseReducedEnergy()
{
    m_reducedEnergy.clear();
    std::vector<Row>().swap(m_reducedEnergy);
    m_reducedEnergyStore.reset();
    std::vector<double>().swap(m_baseReducedRhs);
    std::vector<double>().swap(m_baseReducedWeight);
}

size_t MixedIntegerLeastSquares::unfixedIntegerJumps() const
{
    if (m_values.empty() || m_fixed.size() != m_kernelSize)
        return 0;
    size_t unfixed = 0;
    for (size_t i = 0; i < m_kernelSize; ++i) {
        if (m_period[i] > 0 && !m_fixed[i])
            ++unfixed;
    }
    return unfixed;
}

MixedIntegerLeastSquares::PolishStatus MixedIntegerLeastSquares::polishFixedWithGroupWeights(
    const std::vector<double>& groupWeights, bool releaseReduced, PolishingDetails* details)
{
    if (nullptr != details) {
        details->weightsUnchanged = false;
        details->unfixedIntegerJumps = unfixedIntegerJumps();
    }
    if (m_pass < 3 || 0 == m_kernelSize || m_values.size() != m_kernelSize) {
        return PolishStatus::Skipped;
    }
    if (!converged()) {
        // The gate that used to be invisible: the polish only runs on a fully fixed
        // integer set, so a solve that stopped with jumps still free looked exactly
        // like a polish that ran and failed.
        return PolishStatus::NotConverged;
    }
    bool weightsChanged = false;
    const size_t count = m_reducedEnergy.size();
    for (size_t i = 0; i < count; ++i) {
        if (m_reducedEnergy[i].group >= groupWeights.size())
            continue;
        const double factor = std::max(1e-12, groupWeights[m_reducedEnergy[i].group]);
        if (i >= m_baseReducedWeight.size())
            continue;
        const double targetWeight = m_baseReducedWeight[i] * factor;
        if (std::fabs(targetWeight - m_reducedEnergy[i].weight)
            > 1e-15 * std::max(1.0, m_reducedEnergy[i].weight)) {
            m_reducedEnergy[i].weight = targetWeight;
            weightsChanged = true;
        }
    }
    if (!weightsChanged) {
        // Every group weight already matched: there is no new system to solve, so
        // the call is a no-op rather than a success or a failure.
        if (nullptr != details)
            details->weightsUnchanged = true;
        if (releaseReduced)
            releaseReducedEnergy();
        return PolishStatus::Skipped;
    }

    // Release the cached unconstrained/masked factorization before allocating the
    // final polish solver; otherwise both PARDISO/Eigen normal solvers sit in
    // memory simultaneously at peak working set.
    m_system.reset();

    ConstrainedLeastSquares polished(m_kernelSize);
    if (m_iterativeMode)
        polished.startIterative();
    // Row by row into two scratch arrays: the system takes the numbers by span,
    // so neither side packs a pair vector per row.
    std::vector<size_t> variables;
    std::vector<double> values;
    for (const Row& energy : m_reducedEnergy) {
        variables.clear();
        values.clear();
        for (const Coeff& coefficient : energy.coefficients) {
            variables.push_back(coefficient.index);
            values.push_back(coefficient.a);
        }
        polished.addEnergy(variables, values, energy.rhs, energy.weight);
    }
    if (releaseReduced)
        releaseReducedEnergy();
    for (size_t i = 0; i < m_kernelSize; ++i) {
        if (m_fixed[i])
            polished.addConstraint({ { i, 1.0 } },
                double(m_period[i]) * std::round(m_values[i] / double(m_period[i])));
    }
    std::vector<double> nextValues;
    if (!polished.solve(&nextValues) || nextValues.size() != m_kernelSize)
        return PolishStatus::SolveFailed;
    for (const double value : nextValues) {
        if (!std::isfinite(value))
            return PolishStatus::SolveFailed;
    }
    m_values.swap(nextValues);
    return PolishStatus::Converged;
}

bool MixedIntegerLeastSquares::solveIteration()
{
    if (m_pass < 3 || m_kernelSize == 0)
        return false;
    if (m_values.empty()) {
        m_values.assign(m_kernelSize, 0.0);
        m_fixed.assign(m_kernelSize, false);
    } else {
        std::vector<std::pair<double, size_t>> unfixed;
        size_t totalIntegerVars = 0;
        for (size_t i = 0; i < m_kernelSize; ++i) {
            if (m_period[i] <= 0)
                continue;
            ++totalIntegerVars;
            if (!m_fixed[i]) {
                const double scaled = m_values[i] / double(m_period[i]);
                const double distance = std::fabs(scaled - std::round(scaled));
                unfixed.emplace_back(distance, i);
            }
        }
        if (!unfixed.empty()) {
            const double nearIntegerTolerance = 1e-2;
            size_t nearCount = 0;
            double minDistance = unfixed.front().first;
            for (const auto& [distance, varIndex] : unfixed) {
                (void)varIndex;
                if (distance < minDistance)
                    minDistance = distance;
                if (distance <= nearIntegerTolerance)
                    ++nearCount;
            }

            // Lock near-integer variables first (capped at half of unfixed when
            // many are close so relaxation continues propagating); otherwise adapt
            // the batch quota to rounding ambiguity (14% when clear, 10% when
            // highly ambiguous) instead of a fixed 20% hard lock.
            size_t lockCount = std::min(nearCount, std::max<size_t>(1, unfixed.size() / 2));
            const size_t stepQuota = minDistance <= 0.20
                ? std::max<size_t>(1, (totalIntegerVars + 6) / 7)
                : std::max<size_t>(1, (totalIntegerVars + 9) / 10);
            const size_t minBatch = unfixed.size() <= 2
                ? unfixed.size()
                : std::min(unfixed.size(), stepQuota);
            if (lockCount < minBatch)
                lockCount = minBatch;

            if (lockCount < unfixed.size()) {
                std::partial_sort(unfixed.begin(), unfixed.begin() + lockCount, unfixed.end(),
                    [](const std::pair<double, size_t>& a, const std::pair<double, size_t>& b) {
                        if (a.first != b.first)
                            return a.first < b.first;
                        return a.second < b.second;
                    });
            }
            for (size_t k = 0; k < lockCount; ++k)
                m_fixed[unfixed[k].second] = true;
        }
    }
    if (nullptr == m_system) {
        m_system = std::make_unique<ConstrainedLeastSquares>(m_kernelSize);
        if (m_iterativeMode)
            m_system->startIterative();
        // Same hand-over as in polishFixedWithGroupWeights: two scratch arrays
        // and a span, not a pair vector per row.
        std::vector<size_t> variables;
        std::vector<double> values;
        for (const Row& energy : m_reducedEnergy) {
            variables.clear();
            values.clear();
            for (const Coeff& coefficient : energy.coefficients) {
                variables.push_back(coefficient.index);
                values.push_back(coefficient.a);
            }
            m_system->addEnergy(variables, values, energy.rhs, energy.weight);
        }
    }
    m_system->clearConstraints();
    for (size_t i = 0; i < m_kernelSize; ++i)
        if (m_fixed[i])
            m_system->addConstraint({ { i, 1.0 } }, double(m_period[i]) * std::round(m_values[i] / double(m_period[i])));
    const bool solved = m_system->solve(&m_values);
    m_iterativeMode = m_iterativeMode || m_system->solvedIteratively();
    return solved;
}

bool MixedIntegerLeastSquares::converged() const
{
    if (m_values.empty())
        return false;
    for (size_t i = 0; i < m_kernelSize; ++i)
        if (m_period[i] > 0 && !m_fixed[i])
            return false;
    return true;
}

void MixedIntegerLeastSquares::line(size_t i, std::vector<Coeff>* out) const
{
    out->clear();
    out->push_back({ i, 1.0 });
    *out = throughM0(*out);
    if (m_m1.empty())
        return;
    *out = throughM1(*out);
    if (m_m2.rows.empty())
        return;
    *out = multiply(*out, m_m2);
}

double MixedIntegerLeastSquares::value(size_t i) const
{
    double v = 0;
    if (i >= m_size)
        return v;
    for (const Coeff& x : kernelLine(i))
        if (x.index < m_values.size())
            v += x.a * m_values[x.index];
    return v;
}

size_t MixedIntegerLeastSquares::kernelSize() const { return m_kernelSize; }

size_t MixedIntegerLeastSquares::integerKernelVariableCount() const
{
    size_t count = 0;
    for (size_t i = 0; i < m_kernelSize; ++i)
        if (m_period[i] > 0)
            ++count;
    return count;
}

size_t MixedIntegerLeastSquares::originalIntegerVariableCount() const
{
    size_t count = 0;
    for (int p : m_initialPeriod)
        if (p > 0)
            ++count;
    return count;
}
}
