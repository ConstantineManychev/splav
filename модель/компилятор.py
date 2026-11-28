import os
import pathlib
import subprocess
import sys

КОРЕНЬ = pathlib.Path(__file__).resolve().parent.parent
СПЛАВ = pathlib.Path(os.environ.get("SPLAV", КОРЕНЬ / "сборка" / "dev" / "bin" / ("сплав.exe" if sys.platform == "win32" else "сплав")))
БИБЛИОТЕКА = КОРЕНЬ / "библиотека"
СЛУЖЕБНЫЕ = {"пакет.спл", "сборка.спл"}


def есть():
    return СПЛАВ.exists()


def проверить_компилятором(путь):
    итог = subprocess.run([str(СПЛАВ), "проверить", f"--библиотека={БИБЛИОТЕКА}", str(путь)], capture_output=True)
    префикс = f"{путь}:"
    return [строка.removeprefix(префикс) for строка in итог.stderr.decode("utf-8", "replace").splitlines()]


def проверить_пакет_компилятором(корень):
    корень = pathlib.Path(корень)
    return {
        путь.relative_to(корень).as_posix(): проверить_компилятором(путь)
        for путь in sorted(корень.rglob("*.спл"))
        if путь.name not in СЛУЖЕБНЫЕ
    }
