import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class VisionCommands(unittest.TestCase):
    def test_explicit_camera_requests_and_unrelated_speech(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]):
            self.skipTest('C++ compiler not available')
        source = (ROOT / 'components/muse/muse_voice_call.cpp').read_text(encoding='utf-8')
        consume = source.split('static bool consume(', 1)[1].split('static int spoken_number', 1)[0]
        recognize = source.split('static bool is_vision_look_cmd(', 1)[1].split('/* 精确的本地预览口令', 1)[0]
        support = '''
#include <cstddef>
constexpr size_t strlen(const char *text) {
    size_t length = 0;
    while (text[length]) ++length;
    return length;
}
constexpr int strncmp(const char *left, const char *right, size_t length) {
    for (size_t index = 0; index < length; ++index) {
        if (left[index] != right[index]) return left[index] < right[index] ? -1 : 1;
        if (!left[index]) return 0;
    }
    return 0;
}
constexpr int strcmp(const char *left, const char *right) {
    return strncmp(left, right, strlen(right) + 1);
}
'''
        program = support + 'constexpr bool consume(' + consume
        program += 'constexpr bool is_vision_look_cmd(' + recognize.replace('static const char *const', 'const char *const')
        accepted = (
            '拍照', '拍张照', '请帮我拍照看看这是什么', '看一眼', '请看一眼桌上的物品',
            '看看这是什么？', '看一下这是什么', '用摄像头看看这是什么',
            '拍照读字', '拍照翻译成中文', '读一下眼前的字', '读一下上面的字',
            '翻译眼前的文字', '翻译上面的文字', '請幫我拍照讀字', '看看這是什麼',
        )
        rejected = (
            '', '你好', '打开摄像头', '关闭摄像头', '打开预览', '暂停番茄钟',
            '不要拍照', '别看一眼', '你会拍照吗', '今天适合拍照', '翻译这句话',
            '读一下这句话', '看看天气',
        )
        for phrase in accepted:
            program += f'\nstatic_assert(is_vision_look_cmd("{phrase}"));'
        for phrase in rejected:
            program += f'\nstatic_assert(!is_vision_look_cmd("{phrase}"));'
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'vision_commands.cpp'
            path.write_text(program, encoding='utf-8')
            result = subprocess.run(
                [*compiler, '-std=c++17', '-fno-builtin', '-fsyntax-only', str(path)],
                capture_output=True, text=True, encoding='utf-8',
            )
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == '__main__':
    unittest.main()
