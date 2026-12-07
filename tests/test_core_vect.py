import numpy
import pytest

import correctionlib._core as core
from correctionlib import schemav2 as schema


def wrap(*corrs):
    cset = schema.CorrectionSet(
        schema_version=schema.VERSION,
        corrections=list(corrs),
    )
    return core.CorrectionSet.from_string(cset.model_dump_json())


def test_core_vectorized():
    cset = wrap(
        schema.Correction(
            name="test",
            version=1,
            inputs=[
                schema.Variable(name="a", type="real"),
                schema.Variable(name="b", type="int"),
                schema.Variable(name="c", type="string"),
            ],
            output=schema.Variable(name="a scale", type="real"),
            data={
                "nodetype": "category",
                "input": "b",
                "content": [
                    {
                        "key": 1,
                        "value": {
                            "nodetype": "formula",
                            "expression": "x",
                            "parser": "TFormula",
                            "variables": ["a"],
                        },
                    }
                ],
                "default": -99.0,
            },
        )
    )
    corr = cset["test"]

    assert corr.evaluate(0.3, 1, "") == 0.3
    assert corr.evalv(0.3, 1, "") == 0.3
    numpy.testing.assert_array_equal(
        corr.evalv(numpy.full(10, 0.3), 1, ""),
        numpy.full(10, 0.3),
    )
    numpy.testing.assert_array_equal(
        corr.evalv(0.3, numpy.full(10, 1), ""),
        numpy.full(10, 0.3),
    )
    numpy.testing.assert_array_equal(
        corr.evalv(numpy.full(10, 0.3), numpy.full(10, 1), ""),
        numpy.full(10, 0.3),
    )
    with pytest.raises(ValueError):
        corr.evalv(numpy.full(5, 0.3), numpy.full(10, 1), "")
    with pytest.raises(ValueError):
        corr.evalv(numpy.full((10, 2), 0.3), 1, "")
    with pytest.raises(ValueError):
        corr.evalv(0.3)
    with pytest.raises(ValueError):
        corr.evalv(0.3, 1, 1, 1)
    with pytest.raises(ValueError):
        corr.evalv(0.3, 1, numpy.full(10, "asdf"))
    with pytest.raises(RuntimeError, match="Input c has wrong type"):
        corr.evalv(numpy.full(10, 0.3), 1, 1)
    with pytest.raises(RuntimeError, match="Input c has wrong type"):
        corr.evalv(numpy.full(0, 0.3), 1, 1)

    a = numpy.linspace(-3, 3, 100)
    b = numpy.arange(100) % 3
    numpy.testing.assert_array_equal(
        corr.evalv(a, b, ""),
        numpy.where(b == 1, a, -99.0),
    )


@pytest.mark.parametrize("nedges", [1, 2, 3, 4, 5, 8, 31, 64, 1000])
def test_binning_lookup(nedges):
    rng = numpy.random.default_rng(nedges)
    edges = numpy.sort(rng.choice(numpy.arange(-1000.0, 1000.0), nedges, replace=False))
    cset = wrap(
        schema.Correction(
            name="test",
            version=1,
            inputs=[schema.Variable(name="x", type="real")],
            output=schema.Variable(name="bin", type="real"),
            data=schema.Binning(
                nodetype="binning",
                input="x",
                edges=list(edges),
                content=[float(i) for i in range(nedges - 1)],
                flow=-1.0,
            ),
        )
    )
    x = numpy.concatenate(
        [
            edges,
            numpy.nextafter(edges, -numpy.inf),
            numpy.nextafter(edges, numpy.inf),
            rng.uniform(edges[0] - 10, edges[-1] + 10, 1000),
            [-numpy.inf, numpy.inf, numpy.nan],
        ]
    )
    idx = numpy.searchsorted(edges, x, side="right") - 1
    expected = numpy.where((idx >= 0) & (idx < nedges - 1), idx, -1.0)
    numpy.testing.assert_array_equal(cset["test"].evalv(x), expected)
