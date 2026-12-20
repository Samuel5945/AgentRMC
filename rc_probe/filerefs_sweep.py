"""提取器改动前后的全宿主真实正文对比——防「修好一个 Agent 的附件、坏掉另一个」。

用法（仓库根目录）：
    python rc_probe/filerefs_sweep.py [--base HEAD]

做三件事：
  1. AgentRMCTranscriptTest 设 AGENTRMC_REAL_SWEEP，把本机 7 个宿主（WorkBuddy /
     WorkBuddy AI / Qoder / Qoder CN / ZCode / OpenSquilla / DSH）最近会话里的
     assistant 正文导出成 JSON（只读宿主库）；
  2. 用「--base 提交里的 FileRefs」和「工作区里的 FileRefs」各编一个几十行的
     控制台程序，对同一批正文各跑一遍 mentionedAbsPaths；
  3. 逐条对比，报告写进输出目录的 report.txt：
       - 回退：旧认得、新不认的——**必须为 0**，不为 0 就逐条看是不是真丢了；
       - 新增：新认得、旧不认的——逐条看是不是真路径。
     退出码：有回退 = 1。

起因（2026-12-19 用户）：认路径的规则散在三处，每个宿主写链接的习惯不同，修好
一种写法就砸中另一种。提取器（core/FileRefs.cpp）只此一处之后，这条对比就是
「改了提取器要把所有宿主的写法跑一遍」的可执行形式。

前提：native\\build\\Release\\AgentRMCTranscriptTest.exe 已构建（跑过
native\\tools\\build.bat 即可）；本机有 VS 与 native\\.qt。
"""
import argparse
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, '..'))
TEST_EXE = os.path.join(REPO, 'native', 'build', 'Release', 'AgentRMCTranscriptTest.exe')
VCVARS = r'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
QT = os.path.join(REPO, 'native', '.qt', '6.8.3', 'msvc2022_64')

# 最小测试桩：对一批正文跑 mentionedAbsPaths。新旧两头用同一份源码，只有
# FileRefs.cpp / .h 换，保证比的是提取器本身。
HARNESS = r'''#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <cstdio>
#include "core/FileRefs.h"
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    QFile in(QString::fromLocal8Bit(argv[1]));
    if (!in.open(QIODevice::ReadOnly)) return 3;
    const QJsonArray texts = QJsonDocument::fromJson(in.readAll()).array();
    QJsonArray out;
    for (const QJsonValue &v : texts) {
        QJsonArray paths;
        for (const QString &p : FileRefs::mentionedAbsPaths(v.toString())) paths.append(p);
        out.append(paths);
    }
    QFile sink(QString::fromLocal8Bit(argv[2]));
    sink.open(QIODevice::WriteOnly);
    sink.write(QJsonDocument(out).toJson(QJsonDocument::Compact));
    return 0;
}
'''


def build(out_dir, base):
    """Build sweep_old.exe (FileRefs at <base>) and sweep_new.exe (working tree)."""
    old = os.path.join(out_dir, 'old', 'src', 'core')
    new = os.path.join(out_dir, 'new', 'src', 'core')
    for d in (old, new):
        os.makedirs(d)
    for name in ('FileRefs.cpp', 'FileRefs.h'):
        blob = subprocess.run(
            ['git', '-C', REPO, 'show', '%s:native/src/core/FileRefs%s'
             % (base, name[len('FileRefs'):])],
            check=True, stdout=subprocess.PIPE).stdout
        with open(os.path.join(old, name), 'wb') as fh:
            fh.write(blob)
        shutil.copy(os.path.join(REPO, 'native', 'src', 'core', name),
                    os.path.join(new, name))
    with io.open(os.path.join(out_dir, 'harness.cpp'), 'w', encoding='utf-8',
                 newline='\n') as fh:
        fh.write(HARNESS)
    flags = ('/nologo /std:c++17 /utf-8 /EHsc /MD /O2 /DNOMINMAX /Zc:__cplusplus '
             '/permissive- /I"%s\\include" /I"%s\\include\\QtCore"' % (QT, QT))
    lines = ['@echo off', 'setlocal',
             'call "%s" >nul' % VCVARS, 'if errorlevel 1 exit /b 1',
             'cd /d "%s"' % out_dir]
    for side in ('old', 'new'):
        lines.append(
            'cl %s /I%s\\src harness.cpp %s\\src\\core\\FileRefs.cpp '
            '/Fe:sweep_%s.exe /Fo:%s\\ /link /LIBPATH:"%s\\lib" Qt6Core.lib'
            % (flags, side, side, side, side, QT))
        lines.append('if errorlevel 1 exit /b 1')
    bat = os.path.join(out_dir, 'build_sweep.bat')
    with io.open(bat, 'w', encoding='ascii', newline='\r\n') as fh:
        fh.write('\r\n'.join(lines) + '\r\n')
    log = os.path.join(out_dir, 'build.log')
    with open(log, 'wb') as fh:
        rc = subprocess.call(['cmd', '/c', bat], stdout=fh, stderr=subprocess.STDOUT)
    if rc != 0:
        sys.stderr.write('build failed, see %s\n' % log)
        sys.exit(2)


def norm(p):
    """旧版不做规范化（反斜杠原样换、不折 //'），对比前两边拉平。"""
    p = p.replace('\\', '/')
    while p.endswith(('）', '】', '》', ' ')):
        p = p[:-1]
    while '//' in p:
        p = p.replace('//', '/')
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--base', default='HEAD',
                    help='旧提取器所在的提交（默认 HEAD，即还没提交的改动之前）')
    args = ap.parse_args()
    if not os.path.isfile(TEST_EXE):
        sys.stderr.write('missing %s (run native\\tools\\build.bat first)\n' % TEST_EXE)
        return 2
    out_dir = tempfile.mkdtemp(prefix='agentrmc_filerefs_sweep_')
    texts_path = os.path.join(out_dir, 'texts.json')
    env = dict(os.environ)
    env['AGENTRMC_REAL_SWEEP'] = texts_path
    # 测试 exe 的 QTemporaryDir 之类要写 temp：沙箱里指到仓库内才写得进。
    tmp_in_repo = os.path.join(REPO, 'tmp_test')
    env.setdefault('TEMP', tmp_in_repo)
    env.setdefault('TMP', tmp_in_repo)
    dump = subprocess.run([TEST_EXE], env=env, cwd=out_dir,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    sys.stdout.write(dump.stdout.decode('utf-8', 'replace'))
    if not os.path.isfile(texts_path):
        sys.stderr.write('dump failed\n')
        return 2
    build(out_dir, args.base)
    run_env = dict(os.environ)
    run_env['PATH'] = os.path.join(QT, 'bin') + os.pathsep + run_env.get('PATH', '')
    results = {}
    for side in ('old', 'new'):
        res = os.path.join(out_dir, side + '.json')
        subprocess.run([os.path.join(out_dir, 'sweep_%s.exe' % side), texts_path, res],
                       env=run_env, check=True, stdout=subprocess.DEVNULL)
        results[side] = json.load(io.open(res, encoding='utf-8'))
    texts = json.load(io.open(texts_path, encoding='utf-8'))
    old, new = results['old'], results['new']

    lost, gained = [], []
    n_old = n_new = same = 0
    for t, o, n in zip(texts, old, new):
        so = {norm(p) for p in o}
        sn = {norm(p) for p in n}
        n_old += len(so)
        n_new += len(sn)
        if so == sn and so:
            same += 1
        if so - sn:
            lost.append((t, sorted(so - sn)))
        if sn - so:
            gained.append((t, sorted(sn - so)))

    out = ['texts: %d' % len(texts),
           'texts with any path: old %d, new %d'
           % (sum(1 for o in old if o), sum(1 for n in new if n)),
           'paths (deduped per text): old %d, new %d' % (n_old, n_new),
           'texts identical: %d' % same,
           'REGRESSIONS (old found, new lost): %d' % len(lost),
           'GAINS (new found, old missed): %d' % len(gained), '']
    for title, rows in (('=== regressions', lost), ('=== gains', gained)):
        out.append(title)
        for t, ps in rows:
            out.append('  ' + json.dumps(ps, ensure_ascii=False))
            out.append('    text: ' + t[:400].replace('\n', ' / '))
        out.append('')
    report = os.path.join(out_dir, 'report.txt')
    with io.open(report, 'w', encoding='utf-8') as fh:
        fh.write('\n'.join(out))
    sys.stdout.write('\n'.join(out[:7]) + '\n')
    sys.stdout.write('report: %s\n' % report)
    return 1 if lost else 0


if __name__ == '__main__':
    sys.exit(main())
