#!/usr/bin/env python3
"""Prepare a publisher-provided OSNet person or car model for Firefly RK3588."""

import argparse
import hashlib
import inspect
from pathlib import Path
import runpy
import tempfile


VEHICLE_ONNX_SHA384 = (
    "0515ce72f653c39780d5b87dfed7255d396dd2b1e8b6e91fbaacdfad1da189166343"
    "157273c02f3b0fede3050ef7abb7"
)


def export_person(torchreid, weights, onnx):
    import torch

    model_source = torchreid / "torchreid/models/osnet.py"
    create = runpy.run_path(str(model_source))["osnet_x0_25"]
    model = create(num_classes=1, pretrained=False)
    # The training classifier is unused in eval mode and has a dataset-specific size.
    model.classifier = torch.nn.Identity()
    checkpoint = torch.load(weights, map_location="cpu", weights_only=True)
    state = checkpoint.get("state_dict", checkpoint)
    state = {key.removeprefix("module."): value for key, value in state.items()}
    model.load_state_dict({key: value for key, value in state.items()
                           if not key.startswith("classifier.")}, strict=True)
    model.eval()
    sample = torch.zeros((1, 3, 256, 128), dtype=torch.float32)
    with torch.no_grad():
        embedding = model(sample)
    if embedding.shape != (1, 512) or not torch.isfinite(embedding).all():
        raise RuntimeError("Expected a finite 512-dimensional OSNet embedding")
    options = {"dynamo": False} if "dynamo" in inspect.signature(torch.onnx.export).parameters else {}
    torch.onnx.export(model, sample, str(onnx), opset_version=12, input_names=["rgb"],
                      output_names=["embedding"], **options)


def convert(onnx, staged, mean, std, **input_shape):
    from rknn.api import RKNN

    rknn = RKNN(verbose=False)
    try:
        status = rknn.config(target_platform="rk3588", mean_values=[mean], std_values=[std])
        if status not in (None, 0):
            raise RuntimeError(f"RKNN config failed ({status})")
        status = rknn.load_onnx(model=str(onnx), **input_shape)
        if status != 0:
            raise RuntimeError(f"RKNN load failed ({status})")
        status = rknn.build(do_quantization=False)
        if status != 0:
            raise RuntimeError(f"RKNN build failed ({status})")
        status = rknn.export_rknn(str(staged))
        if status != 0 or not staged.is_file() or staged.stat().st_size == 0:
            raise RuntimeError(f"RKNN export failed ({status})")
    finally:
        rknn.release()


def export_static_vehicle(source, output):
    import onnx

    model = onnx.load(source)
    for tensor, shape in ((model.graph.input[0], [1, 3, 208, 208]),
                          (model.graph.output[0], [1, 512])):
        dims = tensor.type.tensor_type.shape.dim
        if len(dims) != len(shape):
            raise RuntimeError("Unexpected vehicle ONNX tensor rank")
        for dim, size in zip(dims, shape):
            dim.ClearField("dim_param")
            dim.dim_value = size
    del model.graph.value_info[:]
    model = onnx.shape_inference.infer_shapes(model)
    onnx.checker.check_model(model)
    onnx.save(model, output)


def lower_vehicle_instance_norm(source, output):
    import numpy as np
    import onnx
    from onnx import helper, numpy_helper

    model = onnx.load(source)
    graph = model.graph
    weights = {tensor.name: numpy_helper.to_array(tensor) for tensor in graph.initializer}
    nodes = []
    rewritten = 0
    for serial, node in enumerate(graph.node):
        if node.op_type != "InstanceNormalization":
            nodes.append(node)
            continue

        image, scale, bias = node.input
        result, = node.output
        prefix = f"rewrite_in_{serial}_"
        mean, centered, square, variance, safe, std, normal, eps, kernel = (
            prefix + name for name in ("mean", "center", "sq", "variance", "veps", "std", "norm",
                                       "eps", "affine_kernel")
        )
        epsilon = next((attr.f for attr in node.attribute if attr.name == "epsilon"), 1e-5)
        channels = weights[scale].size
        graph.initializer.extend([
            numpy_helper.from_array(np.asarray(epsilon, dtype=np.float32), eps),
            numpy_helper.from_array(weights[scale].reshape(channels, 1, 1, 1), kernel),
        ])
        # Keep per-image/channel statistics, but express the learned affine as
        # a depthwise Conv. This avoids the RKNN fused norm/affine/activation
        # operation that times out on the Firefly's RK3588.
        nodes.extend([
            helper.make_node("GlobalAveragePool", [image], [mean], name=mean),
            helper.make_node("Sub", [image, mean], [centered], name=centered),
            helper.make_node("Mul", [centered, centered], [square], name=square),
            helper.make_node("GlobalAveragePool", [square], [variance], name=variance),
            helper.make_node("Add", [variance, eps], [safe], name=safe),
            helper.make_node("Sqrt", [safe], [std], name=std),
            helper.make_node("Div", [centered, std], [normal], name=normal),
            helper.make_node("Conv", [normal, kernel, bias], [result], name=prefix + "affine",
                             group=channels, kernel_shape=[1, 1]),
        ])
        rewritten += 1

    if rewritten != 6:
        raise RuntimeError("Expected six InstanceNormalization nodes in the vehicle model")
    del graph.node[:]
    graph.node.extend(nodes)
    del graph.value_info[:]
    model = onnx.shape_inference.infer_shapes(model)
    onnx.checker.check_model(model)
    onnx.save(model, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--torchreid", type=Path, help="official deep-person-reid checkout")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--weights", type=Path, help="publisher's OSNet x0.25 person checkpoint")
    source.add_argument("--vehicle-onnx", type=Path, help="original RGB Open Model Zoo vehicle-reid-0001 ONNX")
    parser.add_argument("--static-onnx", action="store_true",
                        help="prepare the car model for OpenCV DNN on CPU")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.weights and args.torchreid is None:
        parser.error("--weights requires --torchreid")
    if args.static_onnx and (not args.vehicle_onnx or args.output.suffix.lower() != ".onnx"):
        parser.error("--static-onnx requires --vehicle-onnx and an .onnx output")
    if args.vehicle_onnx and hashlib.sha384(args.vehicle_onnx.read_bytes()).hexdigest() != VEHICLE_ONNX_SHA384:
        parser.error("vehicle ONNX does not match the original Open Model Zoo checksum")

    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="osnet-export-", dir=output.parent) as directory:
        work = Path(directory)
        staged = work / ("osnet.onnx" if args.static_onnx else "osnet.rknn")
        if args.static_onnx:
            export_static_vehicle(args.vehicle_onnx, staged)
        elif args.vehicle_onnx:
            reference = work / "vehicle-static.onnx"
            lowered = work / "vehicle-npu.onnx"
            export_static_vehicle(args.vehicle_onnx, reference)
            lower_vehicle_instance_norm(reference, lowered)
            convert(lowered, staged, [0, 0, 0], [1, 1, 1])
        else:
            onnx = work / "osnet.onnx"
            export_person(args.torchreid, args.weights, onnx)
            convert(onnx, staged, [123.675, 116.28, 103.53], [58.395, 57.12, 57.375])
        staged.replace(output)
    print(output)


if __name__ == "__main__":
    main()
