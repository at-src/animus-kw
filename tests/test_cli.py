import pytest

from animus import __version__
from animus.cli import main


def test_help_without_command(capsys):
    assert main([]) == 1
    assert "survey" in capsys.readouterr().out


def test_version(capsys):
    with pytest.raises(SystemExit) as e:
        main(["--version"])
    assert e.value.code == 0
    assert __version__ in capsys.readouterr().out
