import hist
import pytest

from correctionlib.convert import from_histogram


def test_unnamed_histogram():
    h = hist.Hist.new.Reg(2, 0, 2).Reg(2, 0, 2).Double()
    h[...] = [[1, 2], [3, 4]]
    corr = from_histogram(h)
    assert corr.name == "unknown"
    assert corr.output.name == "out"
    assert [var.name for var in corr.inputs] == ["axis0", "axis1"]
    assert corr.to_evaluator().evaluate(0.5, 1.5) == 2.0


def test_distinct_inputs_for_unnamed_axes():
    h = hist.Hist.new.Reg(2, 0, 2).Reg(2, 0, 2).Double()
    h.name = "scale"
    h.label = "weight"
    h[...] = [[1, 2], [3, 4]]
    evaluate = from_histogram(h).to_evaluator().evaluate
    assert evaluate(0.5, 1.5) == 2.0
    assert evaluate(1.5, 0.5) == 3.0


def test_axis_names_override_histogram():
    h = hist.Hist.new.Reg(2, 0, 2, name="x").Reg(2, 0, 2, name="y").Double()
    h.name = "scale"
    h.label = "weight"
    h[...] = [[1, 2], [3, 4]]
    assert [v.name for v in from_histogram(h).inputs] == ["x", "y"]

    corr = from_histogram(h, axis_names=["pt", "eta"])
    assert corr.name == "scale"
    assert corr.output.name == "weight"
    assert [var.name for var in corr.inputs] == ["pt", "eta"]
    assert corr.to_evaluator().evaluate(1.5, 0.5) == 3.0


@pytest.mark.parametrize("names", [["x"], ["x", "y", "z"], ["x", "x"]])
def test_invalid_axis_names(names):
    h = hist.Hist.new.Reg(2, 0, 2).Reg(2, 0, 2).Double()
    h.name = "scale"
    h.label = "weight"
    with pytest.raises(ValueError, match="axis names"):
        from_histogram(h, axis_names=names)
