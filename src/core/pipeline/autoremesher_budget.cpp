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

// The budget accounting, kept in its own translation unit: it only reads members
// and writes one struct, so it costs nothing to move, and autoremesher.cpp sits
// against the R8 file size budget.  Pure move - the declaration in
// autoremesher_internal.h and the call sites do not change.

#include <AutoRemesher/AutoRemesher>

namespace AutoRemesher {

void AutoRemesher::refreshBudgetSummary()
{
    if (!m_budgetSummary.present)
        return;
    // actual/measured/error are a pure function of the current quads, so calling
    // this twice (remesh then finalize) is safe and keeps the numbers describing
    // the mesh that will be delivered rather than the one that came out first.
    m_budgetSummary.actual = m_remeshedQuads.size();
    m_budgetSummary.measuredEfficiency = m_budgetSummary.predicted > 0
        ? (double)m_budgetSummary.actual / (double)m_budgetSummary.predicted
        : 0.0;
    m_budgetSummary.errorPct = m_budgetSummary.requested > 0
        ? ((double)m_budgetSummary.actual - (double)m_budgetSummary.requested)
            / (double)m_budgetSummary.requested * 100.0
        : 0.0;
    // The two halves measuredEfficiency mixes: extraction yield, then post-work.
    m_budgetSummary.qexYield = m_budgetSummary.predicted > 0 ? (double)m_budgetSummary.extracted / (double)m_budgetSummary.predicted : 0.0;
    m_budgetSummary.postGain = m_budgetSummary.extracted > 0 ? (double)m_budgetSummary.actual / (double)m_budgetSummary.extracted : 0.0;
    m_budgetSummary.holesFacesAdded = m_holeStats.facesAdded;
    m_budgetSummary.mirrorFacesAdded = m_symmetryStats.mirroredFaces;
    m_budgetSummary.actualIncludesHoleFaces = m_budgetSummary.holesFacesAdded > 0;
    m_budgetSummary.actualIncludesMirrorFaces = m_budgetSummary.mirrorFacesAdded > 0;
}

} // namespace AutoRemesher
