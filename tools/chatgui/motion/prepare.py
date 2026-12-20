"""Подготовить локальную сборку интерполяции Windows UCRT64 или Linux. Все зависимости и веса остаются внутри build."""
import argparse
import concurrent.futures
import hashlib
import importlib
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import zipfile

HERE = Path(__file__).resolve().parent
RIFE = 'nihui/rife-ncnn-vulkan/a7532fc3f9f8f008cd6eecd6f2ffe2a9698e0cf7'
AMT = 'MCG-NKU/AMT/70f988fbfc0d3d458beba1ee49caf876e57968fe'


def download(url, out, digest):
    if out.exists() and hashlib.sha256(out.read_bytes()).hexdigest() == digest:
        return
    out.parent.mkdir(parents=True, exist_ok=True)
    temp = out.with_suffix(out.suffix + '.part')
    subprocess.run(['curl', '--retry', '3', '-fsSL', url, '-o', temp], check=True)
    if hashlib.sha256(temp.read_bytes()).hexdigest() != digest:
        raise ValueError(f'SHA-256 mismatch: {url}')
    temp.replace(out)
    print(f'Verified {out.name}', flush=True)


def fetch(repo, out, manifest):
    def get(line):
        digest, name = line.split()
        download(f'https://raw.githubusercontent.com/{repo}/{name}', out / name, digest)
    with concurrent.futures.ThreadPoolExecutor(5) as pool:
        list(pool.map(get, (HERE / manifest).read_text().splitlines()))


def flow_graph(original, scale):
    # RIFE 4.6: уменьшаем только входы предсказателя. Итоговые warp_6/7 читают полноразмерные оригиналы.
    # Интерполируем поле смещений в пикселях и логиты маски до применения sigmoid.
    if scale == 1:
        return original
    lines = original.splitlines()
    result = lines[:2]
    for line in lines[2:]:
        parts = line.split()
        layer = parts[1]
        if layer in ('splitncnn_0', 'splitncnn_1', 'splitncnn_2'):
            name = parts[4]
            source = name
            if name != 'in2':
                source = f'src_{name}'
                result.append(f'Split dup_{name} 1 2 {name} {source} full_{name}')
                parts[3] = '4'
                parts.pop(6)
            result.append(f'Interp reduce_{name} 1 1 {source} small_{name} 0=2 1={1/scale} 2={1/scale}')
            parts[4] = f'small_{name}'
        elif layer == 'splitncnn_45':
            result.append(f'Interp flow_full 1 1 327 flow_big 0=2 1={scale} 2={scale}')
            result.append(f'BinaryOp flow_amp 1 1 flow_big flow_scaled 0=2 1=1 2={scale}')
            parts[4] = 'flow_scaled'
        elif layer == 'sigmoid_8':
            result.append(f'Interp mask_full 1 1 331 mask_scaled 0=2 1={scale} 2={scale}')
            parts[4] = 'mask_scaled'
        elif layer in ('warp_6', 'warp_7'):
            parts[4] = 'full_in1' if layer == 'warp_6' else 'full_in0'
        result.append(' '.join(parts))
    result[1] = f'{len(result)-2} {sum(int(line.split()[3]) for line in result[2:])}'
    return '\n'.join(result) + '\n'


def build_sdk(root, jobs):
    # Статическая ncnn использует ABI компилятора VibeChat и не требует отдельной библиотеки в пакете.
    windows = sys.platform == 'win32'
    archive = root / 'ncnn-full.zip'
    download('https://github.com/Tencent/ncnn/releases/download/20261020/ncnn-20261020-full-source.zip', archive,
             '699d9acc67489eee0993a551ca1ebc247bbf0f4e33babe1dec810e6a9a52b988')
    source, build, sdk = (root / name for name in ('ncnn-source', 'ncnn-build', 'ncnn-win' if windows else 'ncnn-linux'))
    if not (sdk / 'lib/cmake/ncnn/ncnnConfig.cmake').exists() or not (sdk / 'lib/libncnn.a').exists():
        with zipfile.ZipFile(archive) as package:
            package.extractall(source)
        print(f'Building static ncnn with Vulkan in {build}, jobs={jobs}', flush=True)
        generator = ['-G', 'Ninja'] if windows else []
        subprocess.run(['cmake', *generator, '-S', source, '-B', build, f'-DCMAKE_INSTALL_PREFIX={sdk.as_posix()}',
                        '-DCMAKE_INSTALL_LIBDIR=lib', '-DNCNN_VERSION=20261020',
                        '-DNCNN_VULKAN=ON', '-DNCNN_SHARED_LIB=OFF', '-DNCNN_RUNTIME_CPU=OFF', '-DNCNN_AVX=OFF', '-DNCNN_OPENMP=OFF',
                        '-DNCNN_INT8=OFF', '-DNCNN_BUILD_TOOLS=OFF', '-DNCNN_BUILD_EXAMPLES=OFF',
                        '-DNCNN_BUILD_BENCHMARK=OFF', '-DCMAKE_BUILD_TYPE=Release'], check=True)
        subprocess.run(['cmake', '--build', build, '--target', 'install', f'-j{jobs}'], check=True)


def write_source(path, text):
    # Сохраняем время модификации на повторной сборке, чтобы Ninja не перекомпилировала RIFE.
    if not path.exists() or path.read_text() != text:
        path.write_text(text)


def prepare_rife(root, data, jobs):
    build_sdk(root, jobs)
    shutil.copyfile(root / 'ncnn-source/glslang/LICENSE.txt', data / 'LICENSE-glslang.txt')
    shutil.copyfile(root / 'ncnn-source/LICENSE.txt', data / 'LICENSE-ncnn.txt')
    source = root / 'rife'
    fetch(RIFE, source, 'rife.sha256')
    shutil.copyfile(source / 'LICENSE', data / 'LICENSE-rife.txt')
    model = source / 'models/rife-v4.6'
    for scale in (1, 2, 4):
        folder = data / f'rife-{scale}'
        folder.mkdir(exist_ok=True)
        write_source(folder / 'flownet.param', flow_graph((model / 'flownet.param').read_text(), scale))
        # У трёх графов одинаковые веса. Относительные ссылки сохраняются при переносе пакета.
        weights = folder / 'flownet.bin'
        if sys.platform == 'linux' and scale != 1:
            if not weights.is_symlink() or weights.readlink() != Path('../rife-1/flownet.bin'):
                weights.unlink(missing_ok=True)
                weights.symlink_to('../rife-1/flownet.bin')
        elif not weights.exists() or weights.read_bytes() != (model / 'flownet.bin').read_bytes():
            shutil.copyfile(model / 'flownet.bin', weights)
    src = source / 'src'
    # NCNN 20261020 убрал pack8 Vulkan. На DG2 cooperative matrix вызывает VK_ERROR_DEVICE_LOST.
    warp = (src / 'warp.cpp').read_text().replace('if (opt.use_shader_pack8)', 'if (false)')
    write_source(root / 'warp.cpp', warp)
    # В общем буфере на всех ОС RGB24. Ветка _WIN32 upstream меняет каналы на BGR и ожидает wide-пути.
    # Каталог моделей уже выбран через QDir, относительные имена ASCII.
    write_source(root / 'rife.h', (src / 'rife.h').read_text().replace('#if _WIN32', '#if 0'))
    cpp = (src / 'rife.cpp').read_text().replace('#if _WIN32', '#if 0')
    cpp = cpp.replace('opt.use_fp16_arithmetic = false;', 'opt.use_fp16_arithmetic = true; opt.use_cooperative_matrix = false;')
    cpp = cpp.replace('cmd.submit_and_wait();', 'if (cmd.submit_and_wait() != 0) return -1;')
    cpp = cpp.replace('ex.extract("out0", out_gpu_padded, cmd);', 'if (ex.extract("out0", out_gpu_padded, cmd) != 0) return -1;')
    cpp = cpp.replace('net.load_param(parampath);', 'if (net.load_param(parampath)) throw std::runtime_error("invalid RIFE graph");')
    cpp = cpp.replace('net.load_model(modelpath);', 'if (net.load_model(modelpath)) throw std::runtime_error("invalid RIFE model");')
    # Для уменьшенного входа сохраняем кратность 32 и обрезаем только результат.
    cpp = cpp.replace('+ 31) / 32 * 32', '+ 127) / 128 * 128')
    write_source(root / 'rife.cpp', '#include <stdexcept>\n' + cpp)


def prepare_amt(root, data):
    import torch
    runtime = 'onnxruntime-linux-x64-1.23.2'
    archive = root / 'ort.tgz'
    download(f'https://github.com/microsoft/onnxruntime/releases/download/v1.23.2/{runtime}.tgz', archive,
             '1fa4dcaef22f6f7d5cd81b28c2800414350c10116f5fdd46a2160082551c5f9b')
    with tarfile.open(archive) as sdk:
        sdk.extractall(root, filter='data')
    shutil.copyfile(root / runtime / 'LICENSE', data / 'LICENSE-onnxruntime.txt')
    source = root / 'amt'
    fetch(AMT, source, 'amt.sha256')
    shutil.copyfile(source / 'LICENSE', data / 'LICENSE-AMT.txt')
    weights = root / 'gopro_amt-s.pth'
    download('https://huggingface.co/lalala125/AMT/resolve/main/gopro_amt-s.pth', weights,
             'fbfa84ad78b9c328091bc1a82347d6305cbca3710c0956604c544d14b3092f29')
    sys.path.insert(0, str(source))

    class Amt(torch.nn.Module):
        def __init__(self):
            super().__init__()
            self.net = importlib.import_module('networks.AMT-S').Model()
            self.net.load_state_dict(torch.load(weights, map_location='cpu', weights_only=True)['state_dict'])

        def forward(self, first, second, timestep):
            return self.net(first, second, timestep, eval=True)['imgt_pred']

    torch.set_num_threads(4)
    with torch.no_grad():
        frames = (torch.rand(1, 3, 128, 192), torch.rand(1, 3, 128, 192), torch.tensor([[[[.25]]]]))
        axes = {name: {2: 'height', 3: 'width'} for name in ('first', 'second', 'frame')}
        torch.onnx.export(Amt().eval(), frames, data / 'amt-s.onnx', input_names=['first', 'second', 'timestep'],
                          output_names=['frame'], dynamic_axes=axes, opset_version=18, dynamo=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=HERE.parent / 'build')
    parser.add_argument('--amt', action='store_true', help='Экспортировать AMT-S GoPro для ONNX Runtime (CC BY-NC 4.0)')
    parser.add_argument('-j', type=int, default=8, help='Число параллельных задач сборки ncnn')
    args = parser.parse_args()
    deps = args.build.resolve() / 'motion-deps'
    models = args.build.resolve() / 'motion-data'
    models.mkdir(parents=True, exist_ok=True)
    prepare_rife(deps, models, args.j)
    if args.amt:
        prepare_amt(deps, models)
    print(f'Motion models ready in {models}')
