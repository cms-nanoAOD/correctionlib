import numpy as np
import pytest

from correctionlib import convert


class Histogram:
    def __init__(self, axes, values):
        self.axes = axes
        self._values = np.asarray(values)

    def values(self):
        return self._values


def test_from_histogram_gap():
    hist = Histogram([[(0.0, 1.0), (2.0, 3.0)]], [10.0, 20.0])
    # An edge list [0, 2, 3] would assign the first weight to the gap.
    with pytest.raises(ValueError, match="contiguous"):
        convert.from_histogram(hist)


def test_from_histogram_overlap():
    x = [(0.0, 1.0), (1.0, 4.0)]
    y = [(0.0, 2.0), (1.0, 3.0)]
    hist = Histogram([x, y], [[10.0, 20.0], [30.0, 40.0]])
    with pytest.raises(ValueError, match="contiguous"):
        convert.from_histogram(hist)


def test_from_histogram_contiguous():
    x = [(0.0, 1.0), (1.0, 4.0)]
    y = [(-2.0, -1.0), (-1.0, 2.0), (2.0, 3.0)]
    hist = Histogram([x, y], np.asfortranarray([[1.0, 2.0, 3.0], [4.0, 5.0, 6.0]]))
    corr = convert.from_histogram(hist).to_evaluator()
    np.testing.assert_array_equal(
        corr.evaluate(np.array([[0.5], [1.0]]), np.array([-1.5, -1.0, 2.0])),
        hist.values(),
    )
