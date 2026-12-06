/*
 *  Copyright (c) 2020 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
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
 
#include "axisalignedboundingboxtree.h"

const size_t AxisAlignedBoudingBoxTree::m_leafMaxNodeSize = 20;

AxisAlignedBoudingBoxTree::AxisAlignedBoudingBoxTree(const std::vector<AxisAlignedBoudingBox> *boxes,
        const std::vector<size_t> &boxIndices,
        const AxisAlignedBoudingBox &outterBox)
{
    m_boxes = boxes;
    
    m_order = boxIndices;
    // A split halves a run until it fits a leaf, so the node count is about
    // 2 * n / m_leafMaxNodeSize.  The reserve is a floor, not a bound: children
    // are reached by index, so a deeper tree may still grow the vector.
    m_nodes.reserve(2 * boxIndices.size() / m_leafMaxNodeSize + 2);
    m_boxIndicesOrderList.resize(boxIndices.size() + boxIndices.size() + 2);

    Node root;
    root.boundingBox = outterBox;
    root.begin = 0;
    root.end = m_order.size();
    
    if (!boxIndices.empty()) {
        for (const auto &boxIndex: boxIndices) {
            root.center += (*boxes)[boxIndex].center();
        }
        root.center /= (float)boxIndices.size();
    }
    
    m_nodes.push_back(root);

    splitNode(0);

    std::vector<size_t>().swap(m_boxIndicesOrderList);
}

const AxisAlignedBoudingBoxTree::Node *AxisAlignedBoudingBoxTree::root() const
{
    return m_nodes.empty() ? nullptr : &m_nodes[0];
}

const std::vector<AxisAlignedBoudingBox> *AxisAlignedBoudingBoxTree::boxes() const
{
    return m_boxes;
}

AxisAlignedBoudingBoxTree::~AxisAlignedBoudingBoxTree()
{
}

void AxisAlignedBoudingBoxTree::splitNode(size_t node)
{
    const size_t count = m_nodes[node].end - m_nodes[node].begin;
    if (count <= m_leafMaxNodeSize)
        return;
    const size_t begin = m_nodes[node].begin;
    const auto &splitBox = m_nodes[node].boundingBox;
    const Vector3 &lower = splitBox.lowerBound();
    const Vector3 &upper = splitBox.upperBound();
    for (size_t i = 0; i < 3; ++i)
        m_spans[i] = {i, upper[i] - lower[i]};
    size_t longestAxis = std::max_element(m_spans.begin(), m_spans.end(), [](const std::pair<size_t, float> &first,
        const std::pair<size_t, float> &second) {
        return first.second < second.second;
    })->first;
    auto splitPoint = m_nodes[node].center[longestAxis];

    // Left runs are written backwards from the middle of the scratch and right
    // runs forwards from just past it, which is what decides the order inside a
    // leaf: a query returns the left run reversed and the right run as found.
    size_t leftOffset = count;
    size_t rightOffset = count - 1;
    size_t leftCount = 0;
    size_t rightCount = 0;
    for (size_t i = 0; i < count; ++i) {
        const size_t boxIndex = m_order[begin + i];
        const AxisAlignedBoudingBox &box = (*m_boxes)[boxIndex];
        const auto &center = box.center()[longestAxis];
        if (center < splitPoint) {
            m_boxIndicesOrderList[--leftOffset] = boxIndex;
            ++leftCount;
        } else {
            m_boxIndicesOrderList[++rightOffset] = boxIndex;
            ++rightCount;
        }
    }
    
    if (0 == leftCount) {
        leftCount = rightCount / 2;
        rightCount -= leftCount;
        leftOffset = rightOffset - count + 1;
    } else if (0 == rightCount) {
        rightCount = leftCount / 2;
        leftCount -= rightCount;
        rightOffset = leftOffset + count - 1;
    }
    
    const size_t middle = leftOffset + leftCount - 1;
    
    // The children are described first and appended afterwards: appending can
    // reallocate m_nodes, and a reference into it must not outlive that.
    Node leftChild;
    Node rightChild;
    for (size_t i = leftOffset; i <= middle; ++i) {
        const size_t boxIndex = m_boxIndicesOrderList[i];
        const AxisAlignedBoudingBox &box = (*m_boxes)[boxIndex];
        leftChild.boundingBox.update(box.lowerBound());
        leftChild.boundingBox.update(box.upperBound());
        leftChild.center += box.center();
        m_order[begin + (i - leftOffset)] = boxIndex;
    }
    
    for (size_t i = middle + 1; i <= rightOffset; ++i) {
        const size_t boxIndex = m_boxIndicesOrderList[i];
        const AxisAlignedBoudingBox &box = (*m_boxes)[boxIndex];
        rightChild.boundingBox.update(box.lowerBound());
        rightChild.boundingBox.update(box.upperBound());
        rightChild.center += box.center();
        m_order[begin + leftCount + (i - middle - 1)] = boxIndex;
    }

    leftChild.begin = begin;
    leftChild.end = begin + leftCount;
    rightChild.begin = leftChild.end;
    rightChild.end = begin + count;

    const size_t leftIndex = m_nodes.size();
    m_nodes.push_back(leftChild);
    const size_t rightIndex = m_nodes.size();
    m_nodes.push_back(rightChild);
    m_nodes[node].left = leftIndex;
    m_nodes[node].right = rightIndex;

    m_nodes[leftIndex].center /= (float)leftCount;
    splitNode(leftIndex);

    m_nodes[rightIndex].center /= (float)rightCount;
    splitNode(rightIndex);
}
