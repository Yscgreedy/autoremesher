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
 
#ifndef AXIS_ALIGNED_BOUNDING_BOX_TREE_H
#define AXIS_ALIGNED_BOUNDING_BOX_TREE_H
#include <cstddef>
#include <utility>
#include <vector>
#include "axisalignedboundingbox.h"

class AxisAlignedBoudingBoxTree
{
    static const size_t noNode = ~(size_t)0;

public:
    struct Node
    {
        AxisAlignedBoudingBox boundingBox;
        Vector3 center;
        // The run of m_order this node owns, and where its two children sit in
        // m_nodes.  A node used to carry its own copy of its run, which put a
        // fresh copy of everything below it on every level: about sixteen
        // overlapping lists for a million boxes.  One list partitioned in place
        // holds the same runs, in the same order, so a query returns what it did.
        size_t begin = 0;
        size_t end = 0;
        size_t left = noNode;
        size_t right = noNode;
        
        bool isLeaf() const
        {
            return noNode == left && noNode == right;
        };
    };
    
    AxisAlignedBoudingBoxTree(const std::vector<AxisAlignedBoudingBox> *boxes,
        const std::vector<size_t> &boxIndices,
        const AxisAlignedBoudingBox &outterBox);
    const Node *root() const;
    const std::vector<AxisAlignedBoudingBox> *boxes() const;
    ~AxisAlignedBoudingBoxTree();
    void splitNode(size_t node);
    
    void testNodes(const Node *first, 
        const Node *second, 
        const std::vector<AxisAlignedBoudingBox> *secondBoxes,
        std::vector<std::pair<size_t, size_t>> *pairs) const
    {
        if (first->boundingBox.intersectWith(second->boundingBox)) {
            if (first->isLeaf()) {
                if (second->isLeaf()) {
                    for (size_t i = first->begin; i < first->end; ++i) {
                        for (size_t j = second->begin; j < second->end; ++j) {
                            if ((*m_boxes)[m_order[i]].intersectWith((*secondBoxes)[m_order[j]])) {
                                pairs->push_back(std::make_pair(m_order[i], m_order[j]));
                            }
                        }
                    }
                } else {
                    testNodes(first, nodeAt(second->left), secondBoxes, pairs);
                    testNodes(first, nodeAt(second->right), secondBoxes, pairs);
                }
            } else {
                if (second->isLeaf()) {
                    testNodes(nodeAt(first->left), second, secondBoxes, pairs);
                    testNodes(nodeAt(first->right), second, secondBoxes, pairs);
                } else {
                    if (first->end - first->begin < second->end - second->begin) {
                        testNodes(first, nodeAt(second->left), secondBoxes, pairs);
                        testNodes(first, nodeAt(second->right), secondBoxes, pairs);
                    } else {
                        testNodes(nodeAt(first->left), second, secondBoxes, pairs);
                        testNodes(nodeAt(first->right), second, secondBoxes, pairs);
                    }
                }
            }
        }
    }
    
    // Collects the boxes of this tree that intersect the given box.  A single
    // box query used to be done by building a second one-box tree and calling
    // test(), which allocated a node per query; descending this tree and
    // comparing boxes directly is exact and allocation free.
    void query(const AxisAlignedBoudingBox &box, std::vector<size_t> *result) const
    {
        if (m_nodes.empty())
            return;
        queryNode(&m_nodes[0], box, result);
    }

    void queryNode(const Node *node, const AxisAlignedBoudingBox &box,
        std::vector<size_t> *result) const
    {
        if (!node->boundingBox.intersectWith(box))
            return;
        if (node->isLeaf()) {
            for (size_t i = node->begin; i < node->end; ++i)
                if ((*m_boxes)[m_order[i]].intersectWith(box))
                    result->push_back(m_order[i]);
            return;
        }
        queryNode(nodeAt(node->left), box, result);
        queryNode(nodeAt(node->right), box, result);
    }

    static double boxPointDistanceSquared(const AxisAlignedBoudingBox &box, const Vector3 &point)
    {
        const Vector3 &lo = box.lowerBound();
        const Vector3 &hi = box.upperBound();
        double dist2 = 0.0;
        for (size_t i = 0; i < 3; ++i) {
            if (point[i] < lo[i]) {
                const double d = lo[i] - point[i];
                dist2 += d * d;
            } else if (point[i] > hi[i]) {
                const double d = point[i] - hi[i];
                dist2 += d * d;
            }
        }
        return dist2;
    }

    template <typename Visitor>
    void visitNearest(const Vector3 &point, double &bestDistanceSquared, Visitor &&visitor) const
    {
        if (m_nodes.empty())
            return;
        if (boxPointDistanceSquared(m_nodes[0].boundingBox, point) > bestDistanceSquared)
            return;
        visitNearestNode(&m_nodes[0], point, bestDistanceSquared, visitor);
    }

    template <typename Visitor>
    void visitNearestNode(const Node *node, const Vector3 &point,
        double &bestDistanceSquared, Visitor &visitor) const
    {
        if (node->isLeaf()) {
            for (size_t i = node->begin; i < node->end; ++i) {
                const size_t boxIndex = m_order[i];
                if (boxPointDistanceSquared((*m_boxes)[boxIndex], point) > bestDistanceSquared)
                    continue;
                visitor(boxIndex, bestDistanceSquared);
            }
            return;
        }
        const Node *left = nodeAt(node->left);
        const Node *right = nodeAt(node->right);
        const double leftDist2 = boxPointDistanceSquared(left->boundingBox, point);
        const double rightDist2 = boxPointDistanceSquared(right->boundingBox, point);
        if (leftDist2 <= rightDist2) {
            if (leftDist2 <= bestDistanceSquared)
                visitNearestNode(left, point, bestDistanceSquared, visitor);
            if (rightDist2 <= bestDistanceSquared)
                visitNearestNode(right, point, bestDistanceSquared, visitor);
        } else {
            if (rightDist2 <= bestDistanceSquared)
                visitNearestNode(right, point, bestDistanceSquared, visitor);
            if (leftDist2 <= bestDistanceSquared)
                visitNearestNode(left, point, bestDistanceSquared, visitor);
        }
    }

    void test(const Node *first, const Node *second,
        const std::vector<AxisAlignedBoudingBox> *secondBoxes,
        std::vector<std::pair<size_t, size_t>> *pairs) const
    {
        testNodes(first, second, secondBoxes, pairs);
    }
    
private:
    const Node *nodeAt(size_t node) const
    {
        return &m_nodes[node];
    }

    const std::vector<AxisAlignedBoudingBox> *m_boxes = nullptr;
    std::vector<Node> m_nodes;
    std::vector<size_t> m_order;
    // One split's scratch, sized for the root run and released once the tree is
    // built.
    std::vector<size_t> m_boxIndicesOrderList;
    std::vector<std::pair<size_t, float>> m_spans = std::vector<std::pair<size_t, float>>(3);
    
    static const size_t m_leafMaxNodeSize;
};

#endif
