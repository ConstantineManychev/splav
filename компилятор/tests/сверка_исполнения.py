import argparse
import itertools
import os
import pathlib
import subprocess
import sys
import tempfile

КОРЕНЬ = pathlib.Path(__file__).resolve().parents[2]
ПРОГРАММЫ = КОРЕНЬ / "корпус" / "исполнение"
ОТКАЗЫ = ПРОГРАММЫ / "отказы"
ПАНИКИ = ПРОГРАММЫ / "паники"
УРОВНИ = ("0", "2")
КОД_ПАНИКИ = 101
СУФФИКС = ".exe" if os.name == "nt" else ""


def выполнить(команда):
    return subprocess.run([str(часть) for часть in команда], cwd=КОРЕНЬ, capture_output=True, timeout=600)


def имя(путь):
    return путь.relative_to(КОРЕНЬ).as_posix()


def текст(байты):
    return байты.decode("utf-8", errors="replace")


def первая_разница(ожидалось, получено):
    строки = itertools.zip_longest(текст(ожидалось).splitlines(), текст(получено).splitlines())
    for номер, (эталонная, своя) in enumerate(строки, start=1):
        if эталонная != своя:
            return f"строка {номер}: ждали {эталонная!r}, получено {своя!r}"
    return "различаются переводы строк"


def расхождения(эталон, результат):
    замечания = []
    if эталон.returncode != результат.returncode:
        замечания.append(f"код: ждали {эталон.returncode}, получено {результат.returncode}")
    for часть, ожидалось, получено in (("вывод", эталон.stdout, результат.stdout),
                                       ("ошибки", эталон.stderr, результат.stderr)):
        if ожидалось != получено:
            замечания.append(f"{часть}, {первая_разница(ожидалось, получено)}")
    return замечания


def сверить(сплав, путь, временный):
    эталон = выполнить([сплав, "запустить", имя(путь)])
    ожидаемый = КОД_ПАНИКИ if путь.parent == ПАНИКИ else 0
    if эталон.returncode != ожидаемый:
        return [f"интерпретатор: код {эталон.returncode} вместо {ожидаемый}: {текст(эталон.stderr)}"]
    замечания = []
    for уровень in УРОВНИ:
        исполняемый = временный / f"{путь.stem}-{уровень}{СУФФИКС}"
        сборка = выполнить([сплав, "собрать", f"--оптимизация={уровень}", f"--выход={исполняемый}", имя(путь)])
        if сборка.returncode != 0:
            замечания.append(f"O{уровень}: не собрано: {текст(сборка.stderr)}")
            continue
        результат = выполнить([исполняемый])
        замечания += [f"O{уровень}: {замечание}" for замечание in расхождения(эталон, результат)]
    return замечания


def проверить_отказ(сплав, путь, временный):
    ожидаемое = путь.with_suffix(".диаг").read_text(encoding="utf-8").splitlines()
    сборка = выполнить([сплав, "собрать", f"--выход={временный / путь.stem}", имя(путь)])
    строки = текст(сборка.stderr).splitlines()
    полученное = [строка[строка.find(путь.name):] for строка in строки]
    if сборка.returncode == 1 and полученное == ожидаемое:
        return []
    return [f"код {сборка.returncode}, вывод: {полученное!r}"]


def main():
    разбор = argparse.ArgumentParser()
    разбор.add_argument("--сплав", required=True, dest="сплав")
    сплав = pathlib.Path(разбор.parse_args().сплав).resolve()
    случаи = [(путь, сверить) for путь in sorted(ПРОГРАММЫ.rglob("*.спл")) if путь.parent != ОТКАЗЫ]
    случаи += [(путь, проверить_отказ) for путь in sorted(ОТКАЗЫ.glob("*.спл"))]
    неудачи = 0
    with tempfile.TemporaryDirectory() as каталог:
        for путь, проверка in случаи:
            замечания = проверка(сплав, путь, pathlib.Path(каталог))
            if замечания:
                неудачи += 1
                print(f"✗ {имя(путь)}")
                for замечание in замечания:
                    print(f"  {замечание}")
    print(f"итого: {len(случаи) - неудачи} из {len(случаи)}")
    return 1 if неудачи or not случаи else 0


if __name__ == "__main__":
    sys.exit(main())
