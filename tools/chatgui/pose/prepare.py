"""Подготовить модели для нативного помощника, без Python в установщике."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from motion.prepare import download

RTMO = 'https://download.openmmlab.com/mmpose/v1/projects/rtmo/onnx_sdk/'
MODELS = {
    'rtmo-s': (RTMO + 'rtmo-s_8xb32-600e_body7-640x640-dac2bf74_20231211.zip',
               '3da7ad88b209f9da8be87ba5c325610639af04de3b5c8a96649b98cd9e2848a2', 'end2end.onnx'),
    'rtmo-l': (RTMO + 'rtmo-l_16xb16-600e_body7-640x640-b37118ce_20231211.zip',
               '17b361174d759d974879f9fb46d564ae658d004bfa070e6f1c9ad275d3fd6b87', 'end2end.onnx'),
    'yolo26x-pose': ('https://huggingface.co/onnx-community/yolo26x-pose-ONNX/resolve/'
                     'd509b9564770d30c9cf993643b3f29b01f994a35/onnx/model.onnx',
                     '5bff1f4d49f638ab830559fcefe0560e4e9f0e82d861ef2d929114ef48d5c37c', None),
    'pose-heavy': ('https://storage.googleapis.com/mediapipe-models/pose_landmarker/pose_landmarker_heavy/float16/1/pose_landmarker_heavy.task',
                   '64437af838a65d18e5ba7a0d39b465540069bc8aae8308de3e318aad31fcbc7b', 'pose_landmarks_detector.tflite')
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def converter(root):
    # MSYS2 Python не использует Windows wheels. uv либо обычный CPython x64 на машине сборки.
    env = root / 'venv'
    windows = os.name == 'nt'
    python = env / ('Scripts/python.exe' if windows else 'bin/python')
    if 'POSE_PYTHON' in os.environ:
        return os.environ['POSE_PYTHON']
    if shutil.which('uv'):
        if not python.is_file():
            subprocess.run(['uv', 'venv', '--python', '3.12', env], check=True)
        install = ['uv', 'pip', 'install', '--python', python]
    else:
        if not python.is_file():
            base = ['py', '-3.12'] if windows else ['python3']
            subprocess.run([*base, '-m', 'venv', env], check=True)
        install = [python, '-m', 'pip', 'install']
    subprocess.run([*install, '--no-deps', 'pnnx==20261020', 'onnx==1.24.0', 'numpy==2.5.5', 'protobuf==7.37.1',
                    'ml_dtypes==0.7.0', 'typing_extensions==4.16.0', 'tflite==2.18.0', 'flatbuffers==26.12.11'], check=True)
    return python


def prepare(build, profile):
    root, data = build / 'pose-deps', build / 'pose-data'
    root.mkdir(exist_ok=True, parents=True)
    models = ['rtmo-s'] if profile == 'compact' else ['rtmo-l', 'yolo26x-pose']
    models.append('pose-heavy')
    stamp = root / 'models.json'
    version = profile + ':' + digest(HERE / 'convert.py') + digest(HERE / 'prepare.py')
    if stamp.is_file() and data.is_dir():
        info = json.loads(stamp.read_text())
        if info['version'] == version and info['files'] == {p.name: digest(p) for p in data.iterdir()}:
            print(f'Verified pose models ({profile})')
            return
    python = converter(root)
    with tempfile.TemporaryDirectory(dir=root) as work:
        tmp = Path(work)
        stage = tmp / 'data'
        stage.mkdir()
        for name in models:
            url, sha, member = MODELS[name]
            archive = root / (name + '.download')
            download(url, archive, sha)
            source = tmp / (name + ('.tflite' if name == 'pose-heavy' else '.onnx'))
            if member:
                with zipfile.ZipFile(archive) as z:
                    source.write_bytes(z.read(member))
            else:
                shutil.copyfile(archive, source)
            subprocess.run([python, HERE / 'convert.py', source, stage / name, '0' if profile == 'compact' else '1'], cwd=tmp, check=True)
        download('https://raw.githubusercontent.com/opencv/opencv/4.12.0/LICENSE', stage / 'LICENSE-Apache-2.0.txt',
                 'cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30')
        if profile == 'quality':
            download('https://raw.githubusercontent.com/ultralytics/ultralytics/main/LICENSE', stage / 'LICENSE-YOLO.txt',
                     '0d96a4ff68ad6d4b6f1f30f713b18d5184912ba8dd389f86aa7710db079abcb0')
        notices = ['OpenCV 4.12.0, OpenMMLab MMPose RTMO, Google MediaPipe Pose Heavy (Apache 2.0).']
        if profile == 'quality':
            notices.append('Ultralytics YOLO26x-pose (AGPL-3.0). https://github.com/ultralytics/ultralytics')
        notices.extend(MODELS[m][0] for m in models)
        (stage / 'NOTICE.txt').write_text('\n'.join(notices) + '\n')
        if data.exists():
            shutil.rmtree(data)
        stage.rename(data)
    stamp.write_text(json.dumps(dict(version=version, files={p.name: digest(p) for p in data.iterdir()})))
    print(f'Prepared pose models ({profile}) in {data}')


if __name__ == '__main__':
    prepare(Path(sys.argv[1]).resolve(), sys.argv[2])
