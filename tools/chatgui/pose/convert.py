"""Подготовить только нужные для профиля графы. Выполняется на машине сборки."""
import importlib.util
import re
import subprocess
import sys
from pathlib import Path

import numpy as np
import onnx
from onnx import helper, numpy_helper, utils
import tflite


def heavy(path):
    # Ровно набор операций закреплённого MediaPipe Pose Heavy. NHWC -> NCHW.
    model = tflite.Model.GetRootAsModel(path.read_bytes(), 0)
    graph = model.Subgraphs(0)
    names = {v: k for k, v in vars(tflite.BuiltinOperator).items() if type(v) == int}
    options = {v: k for k, v in vars(tflite.BuiltinOptions).items() if type(v) == int}
    nodes, constants, weights = [], [], {}

    def constant(array):
        name = f'k{len(constants)}'
        constants.append(numpy_helper.from_array(np.asarray(array), name))
        return name

    def read(index, dtype):
        tensor = graph.Tensors(index)
        raw = model.Buffers(tensor.Buffer()).DataAsNumpy()
        return np.frombuffer(raw, dtype).reshape(tensor.ShapeAsNumpy())

    def value(index):
        return f'x{index}'

    low, high = constant(np.float32(0)), constant(np.float32(6))
    for i in range(graph.OperatorsLength()):
        op = graph.Operators(i)
        kind = names[model.OperatorCodes(op.OpcodeIndex()).BuiltinCode()]
        args = op.InputsAsNumpy()
        if kind == 'DEQUANTIZE':
            weights[op.Outputs(0)] = read(args[0], '<f2').astype('f')
            continue
        opt = None
        if op.BuiltinOptions():
            opt = getattr(tflite, options[op.BuiltinOptionsType()])()
            opt.Init(op.BuiltinOptions().Bytes, op.BuiltinOptions().Pos)
        activation = getattr(opt, 'FusedActivationFunction', lambda: 0)()
        dest = value(op.Outputs(0))
        inputs, attrs = [value(args[0])], {}
        if kind in ('CONV_2D', 'DEPTHWISE_CONV_2D'):
            name = 'Conv'
            depthwise = kind == 'DEPTHWISE_CONV_2D'
            w = weights[args[1]].transpose((3, 0, 1, 2) if depthwise else (0, 3, 1, 2))
            inputs.extend([constant(w), constant(weights[args[2]])])
            kh, kw = w.shape[-2:]
            sh, sw = opt.StrideH(), opt.StrideW()
            attrs = dict(group=w.shape[0] if depthwise else 1, kernel_shape=[kh, kw], strides=[sh, sw])
            if opt.Padding() == tflite.Padding.SAME:
                _, h, width, _ = graph.Tensors(args[0]).ShapeAsNumpy()
                dh, dw = max(0, kh - ((h-1) % sh + 1)), max(0, kw - ((width-1) % sw + 1))
                attrs['pads'] = [dh//2, dw//2, dh-dh//2, dw-dw//2]
        elif kind == 'PAD':
            name = 'Pad'
            inputs.append(constant(read(args[1], '<i4')[[0, 3, 1, 2]].T.flatten().astype('int64')))
        elif kind == 'ADD':
            name = 'Add'
            inputs.append(value(args[1]))
        elif kind == 'MAX_POOL_2D':
            name, attrs = 'MaxPool', dict(kernel_shape=[2, 2], strides=[2, 2])
        elif kind == 'RESIZE_BILINEAR':
            name, attrs = 'Resize', dict(coordinate_transformation_mode='half_pixel', mode='linear')
            inputs.extend([constant(np.array([], 'f')), constant(np.array([1, 1, 2, 2], 'f'))])
        elif kind == 'LOGISTIC':
            name = 'Sigmoid'
        elif kind == 'RESHAPE':
            name = 'Flatten'
        else:
            raise ValueError(f'Unexpected Heavy operator {kind}')
        nodes.append(helper.make_node(name, inputs, [dest + '_raw' if activation else dest], **attrs))
        if activation:
            if activation != tflite.ActivationFunctionType.RELU6:
                raise ValueError(f'Unexpected activation {activation}')
            nodes.append(helper.make_node('Clip', [dest + '_raw', low, high], [dest]))

    # Используем вероятность присутствия и относительные метрические координаты. Маски и heatmap не нужны.
    inp = helper.make_tensor_value_info('x0', 1, [1, 3, 256, 256])
    outputs = [helper.make_tensor_value_info(value(k), 1, [1, n]) for k, n in [(701, 1), (698, 117)]]
    result = helper.make_model(helper.make_graph(nodes, 'Heavy', [inp], outputs, constants),
                               opset_imports=[helper.make_opsetid('', 11)], ir_version=8)
    return utils.Extractor(result).extract_model(['x0'], [o.name for o in outputs])


def split_detector(path, tail):
    # Статические свёртки на Vulkan. Динамические декодер поз, NMS и TopK на штатном ORT.
    model = onnx.load(path)
    model.graph.input[0].type.tensor_type.shape.dim[0].dim_value = 1
    model = onnx.shape_inference.infer_shapes(model, data_prop=True)
    pattern = r'head.head_module.out_|one2one_cv[23]\.\d\.2\.weight|one2one_cv4_kpts\.\d\.weight'
    heads = [n.output[0] for n in model.graph.node if n.op_type == 'Conv' and re.search(pattern, n.input[1])]
    rtmo = path.name.startswith('rtmo')
    if len(heads) != (8 if rtmo else 9):
        raise ValueError(f'Unexpected detector outputs {heads}')
    extract = utils.Extractor(model)
    onnx.save(extract.extract_model(heads, [o.name for o in model.graph.output]), tail)
    # Первый space-to-depth RTMO дешевле совместить с преобразованием BGR.
    return extract.extract_model(['input.1' if rtmo else model.graph.input[0].name], heads)


def convert(path, target, fp16):
    if path.suffix == '.tflite':
        model = heavy(path)
        # В исходном tflite все веса уже FP16. ORT разворачивает константы один раз при загрузке.
        casts = []
        for t in model.graph.initializer:
            if t.data_type == 1 and len(t.dims) and np.prod(t.dims) > 4:
                name = t.name
                t.CopyFrom(numpy_helper.from_array(numpy_helper.to_array(t).astype('<f2'), name + '_half'))
                casts.append(helper.make_node('Cast', [t.name], [name], to=1))
        for node in casts:
            model.graph.node.insert(0, node)
        onnx.checker.check_model(model)
        onnx.save(model, target.with_suffix('.onnx'))
        return
    model = split_detector(path, target.with_suffix('.onnx'))
    rtmo = path.name.startswith('rtmo')
    shape = '[1,12,320,320]' if rtmo else '[1,3,640,640]'
    if rtmo:
        model.graph.input[0].CopyFrom(helper.make_tensor_value_info('input.1', 1, [1, 12, 320, 320]))
        channels = [1, 4, 17, 256 if path.name == 'rtmo-s.onnx' else 512]
        for i, out in enumerate(model.graph.output):
            size = 40 if i < 4 else 20
            out.CopyFrom(helper.make_tensor_value_info(out.name, 1, [1, channels[i%4], size, size]))
    onnx.checker.check_model(model)
    onnx.save(model, 'net.onnx')
    binary = 'pnnx.exe' if sys.platform == 'win32' else 'pnnx'
    tool = Path(importlib.util.find_spec('pnnx').origin).with_name(binary)
    subprocess.run([tool, 'net.onnx', f'inputshape={shape}', f'fp16={fp16}'], check=True)
    for ext in ('.param', '.bin'):
        Path('net.ncnn' + ext).replace(target.with_suffix(ext))


if __name__ == '__main__':
    convert(Path(sys.argv[1]), Path(sys.argv[2]), int(sys.argv[3]))
