#!/usr/bin/env python3
"""Updates mods made for Cortex Command v6.x so that they work with v7.0.

By default this only reports what it would change. Nothing is written until it's
run with --apply, which first copies every file it's about to change to
Mods/_UpdateBackups/<date and time>/. To undo an update, copy the contents of
that folder back over Mods.

Things that can't be converted without knowing what the mod is meant to do are
left as they were, and listed under "NEEDS A LOOK" with their file and line.
Mods that already support v7 are skipped, so running this again is safe.

Run this from the game's working directory. For example:
    python Tools/update_mods.py
    python Tools/update_mods.py --verbose Dominion.rte "Mappack.rte"
    python Tools/update_mods.py --diff knights.rte
    python Tools/update_mods.py --apply
"""

import argparse
import difflib
import os
import re
import shutil
import sys
import threading
import time
from bisect import bisect_right
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

NEW_VERSION = "7.0.0"
BACKUP_FOLDER = "_UpdateBackups"
MUSIC_FILE = "UpdatedMusic.ini"

# The DynamicSongs that vanilla scripts now play in place of these files.
VANILLA_SONGS = {
    "base.rte/music/dbsoundworks/ccambient4.ogg": "Generic Ambient Music",
    "base.rte/music/dbsoundworks/cc2g.ogg": "Generic Battle Music",
    "base.rte/music/dbsoundworks/ruinexploration.ogg": "Generic Battle Music",
    "base.rte/music/watts/last man.ogg": "Generic Battle Music",
    "base.rte/music/dbsoundworks/bossfight.ogg": "Generic Boss Fight Music",
    "base.rte/music/dbsoundworks/udiedfinal.ogg": "Generic Defeat Music",
    "base.rte/music/dbsoundworks/uwinfinal.ogg": "Generic Victory Music",
}

# The kinds of files that mods refer to by path. The game tries every type of
# sound or image itself, so those only count as missing if none of them exist.
SOUND_TYPES = (".flac", ".ogg", ".wav")
IMAGE_TYPES = (".png", ".bmp")
FILE_TYPES = {ending: types for types in (SOUND_TYPES, IMAGE_TYPES, (".lua",), (".ini",)) for ending in types}

# Files of the game's own modules that are gone, where find_replacement can't
# work out what to use instead. Files that only modded modules have don't belong
# here. The numbered backgrounds have been given names, listed here in order.
_BACKGROUNDS = "Browncoats.rte/Scenes/Objects/BunkerBackgrounds/"
_BACKGROUND_NAMES = [
    "Vent Machinery", "Breaker Box", "Misc A", "Misc A1", "Misc A2", "Misc B", "Misc B1", "Misc B2", "Rectangle Plating X4",
    "Rectangle Plating B 1X", "Hazard Stripe", "Base Hazard Stripe Column", "Bunker Backgrounds", "Fan", "Vent", "Browncoat Banner",
    "Column", "Misc D1", "Misc D2", "Column Lamp", "Base Column", "Small Horizontal Plating", "Vertical Plating A", "Horizontal Plating",
    "Small Plating", "Vertical Plating B", "Square Plating 4X", "Square Plating 1X", "Support Beams 1X", "Number Zero Banner",
    "Number Two Banner", "Number Three Banner", "Number One Banner", "Support Beams 16X", "Support Beam Assembly",
    "Square Plating Assembly", "Lamp Assembly", "Banner Assembly", "Rectangle Plating Assembly", "Fan Assembly", "Misc D", "Lamp Column",
    "Horizontal Column", "Column A", "Column B", "Column D", "Column D1", "Computer B", "Misc C", "Computer A",
]
_BOSS_VOICE = "Browncoats.rte/Actors/Infantry/BrowncoatBoss/Sounds/VO/"
_BOSS_VOICE_LINES = [("DeathEpic", "Death", 3), ("GenericTaunt", "Taunt", 3), ("JumpAttack", "AbilityJumpAttack", 8), ("Monologue", "MonologueOutro", 1),
                     ("OilThrowTaunt", "AbilityOilThrow", 10), ("Pain", "MediumPain", 13), ("ThrowGrunt", "Throw", 4)]
_BREAKABLES = "Browncoats.rte/Scenes/Objects/Breakables/"
REPLACED_FILES = {
    "Base.rte/Devices/Explosives/AntiPersonnelMine/Sounds/MineDetonate.flac": "Base.rte/Sounds/Devices/BeepDetonate.flac",
    "Base.rte/Scenes/Terrains/HorizLand.png": "Base.rte/Scenes/Terrains/ZekarraLowlands.png",
    "Browncoats.rte/Actors/Infantry/BrowncoatLight/HeadA.png": "Browncoats.rte/Actors/Infantry/BrowncoatLight/Head.png",
    _BREAKABLES + "RefineryFuelTankLarge/TestBreak.flac": "Base.rte/Sounds/Explosions/Ballistic/ExplodeLarge1.flac",
    _BREAKABLES + "RefineryFuelTankMedium/TestBreak.flac": "Base.rte/Sounds/Explosions/Ballistic/ExplodeLarge1.flac",
    "Browncoats.rte/Scenes/Yskely Refinery.preview.png": "Browncoats.rte/Scenes/Yskely Refineryv3.preview.png",
    "Browncoats.rte/Scenes/Yskely Refineryv2.preview.png": "Browncoats.rte/Scenes/Yskely Refineryv3.preview.png",
    "Ronin.rte/Devices/Weapons/M1Garand/Sounds/ReloadStart.flac": "Ronin.rte/Devices/Weapons/M1Garand/Sounds/FullReloadStart1.flac",
}
REPLACED_FILES.update({f"{_BACKGROUNDS}{number}.png": f"{_BACKGROUNDS}{name}.png" for number, name in enumerate(_BACKGROUND_NAMES, 1)})
REPLACED_FILES.update({f"{_BOSS_VOICE}{old}{number}.flac": f"{_BOSS_VOICE}{new}{number}.flac"
                       for old, new, count in _BOSS_VOICE_LINES for number in range(1, count + 1)})
REPLACED_FILES = {old.lower(): new for old, new in REPLACED_FILES.items()}

# Presets of the game's own modules that are gone, and what to use instead.
REPLACED_PRESETS = {
    "Browncoats.rte": {
        "AA-50 Thunderer A": "Base Browncoat AA-50",
        "AA-50 Thunderer B": "Base Browncoat AA-50",
        "AA-50 Thunderer C": "Base Browncoat AA-50",
        "AA-50 Thunderer D": "Base Browncoat AA-50",
        "Browncoat Boss Chest Plate": "Browncoat Boss Chestplate",
        "Browncoat Boss JumpPack": "Browncoat Boss Jump Pack",
        "Browncoat Boss VO DeathScripted": "Browncoat Boss VO Death Scripted",
        "Browncoat Boss VO JumpAttack": "Browncoat Boss VO Ability Jump Attack",
        "Browncoat Boss VO OilThrowTaunt": "Browncoat Boss VO Ability Oil Throw",
        "Browncoat Boss VO Pain": "Browncoat Boss VO Medium Pain",
        "Browncoat Boss VO ThrowGrunt": "Browncoat Boss VO Throw",
        "Column Light": "Column Lamp",
        "Computer 1": "Computer A",
        "Computer 2": "Computer B",
        "Light Assembly": "Lamp Assembly",
        "Misc C1": "Misc D1",
        "Misc C2": "Misc D2",
        "Refinery S4 Bank Capturable": "Refinery Bank Capturable",
        "Refinery S4 Gold Vault Capturable": "Refinery Gold Vault Capturable",
        "Vertical Plating": "Vertical Plating A",
        "Yskely Refinery": "Yskely Refineryv3",
        "Yskely Refineryv2": "Yskely Refineryv3",
    },
    "Imperatus.rte": {
        "Imperatus Robot Walk Path": "Imperatus All Purpose Robot Walk Path",
    },
    "Ronin.rte": {
        "Ronin Kar98 Bolt Pull Sound": "Chamber Ronin Kar98",
    },
}

RENAMED_METHODS = {
    "AddNavigatableArea": "AddNavigableArea",
    "ClearNavigatableAreas": "ClearNavigableAreas",
    "GetOptionalArea": "GetArea",
}

# AI functions that moved to SharedBehaviors, with the same arguments.
MOVED_AI_FUNCTIONS = {
    ("HumanBehaviors", name)
    for name in ("BrainSearch", "CalculateThreatLevel", "FaceAlarm", "GetProjectileData", "GetRealVelocity", "GetTeamShootingSkill",
                 "GoToWpt", "Patrol", "PinArea", "ProcessAlarmEvent", "UpdateAverageVel")
} | {("CrabBehaviors", "GoToWpt")}

# What the numbers from 8 up stood for in v6's ControlState. New states were
# added in between, so scripts using plain numbers now get other states.
_OLD_STATES = """BODY_JUMPSTART BODY_JUMP BODY_CROUCH AIM_UP AIM_DOWN AIM_SHARP WEAPON_FIRE WEAPON_RELOAD PIE_MENU_OPENED PIE_MENU_ACTIVE
PIE_MENU_ACTIVE_ANALOG PIE_MENU_ACTIVE_DIGITAL WEAPON_CHANGE_NEXT WEAPON_CHANGE_PREV WEAPON_PICKUP WEAPON_DROP ACTOR_NEXT ACTOR_PREV
ACTOR_BRAIN ACTOR_NEXT_PREP ACTOR_PREV_PREP HOLD_RIGHT HOLD_LEFT HOLD_UP HOLD_DOWN PRESS_PRIMARY PRESS_SECONDARY PRESS_RIGHT PRESS_LEFT
PRESS_UP PRESS_DOWN RELEASE_PRIMARY RELEASE_SECONDARY PRESS_FACEBUTTON RELEASE_FACEBUTTON SCROLL_UP SCROLL_DOWN DEBUG_ONE"""
OLD_CONTROL_STATES = {str(number): "Controller." + name for number, name in enumerate(_OLD_STATES.split(), 8)}
# These two don't have names in Lua, so they have to stay numbers.
OLD_CONTROL_STATES.update({"18": "21", "19": "22"})

REMOVED_AUDIOMAN = {"PlayNextStream", "SetMusicPosition", "GetMusicPosition", "SetTempMusicVolume"}
QUEUE_METHODS = {"ClearMusicQueue", "QueueSilence", "QueueMusicStream"}
REMOVED_KEYS = {"APP1", "APP2", "BRIGHTNESSDOWN", "BRIGHTNESSUP", "CALCULATOR", "COMPUTER", "DISPLAYSWITCH", "KBDILLUMDOWN",
                "KBDILLUMTOGGLE", "KBDILLUMUP", "MAIL", "WWW"}

MUSIC_HELPER = """-- Added when updating this mod to v7.0, to stand in for AudioMan:PlayMusic.
local function PlayMusicFile(path, loops, volume)
	local soundSet = SoundSet();
	soundSet:AddSound(path);
	local music = CreateSoundContainer("Generic Ambient Music SoundContainer", "Base.rte");
	music:SetTopLevelSoundSet(soundSet);
	music.Loops = loops == 1 and 0 or loops;
	if volume >= 0 then
		music.Volume = volume > 1 and volume / 100 or volume;
	end
	MusicMan:ResetMusicState();
	MusicMan:PlayInterruptingMusic(music);
end

"""


# Files are handled as text that turns back into exactly the bytes it came from,
# whatever encoding they're in.
def decode(data):
    return data.decode("utf-8", "surrogateescape")


def encode(text):
    return text.encode("utf-8", "surrogateescape")


class LineIndex:
    def __init__(self, text):
        self.starts = [0] + [match.end() for match in re.finditer("\n", text)]

    def line_of(self, position):
        return bisect_right(self.starts, position)


class Edits:
    """Replacements to make in a text, all given as positions in the original."""

    def __init__(self, text):
        self.text = text
        self.edits = []

    def replace(self, start, end, new_text):
        self.edits.append((start, end, new_text))

    def delete_statement(self, start, end):
        """Removes a statement, along with its line if nothing else is on it."""
        text = self.text
        trailing = re.compile(r"[ \t]*;").match(text, end)
        end = trailing.end() if trailing else end
        line_start = text.rfind("\n", 0, start) + 1
        rest = re.compile(r"[ \t]*\r?(?:\n|\Z)").match(text, end)
        starts_line = not text[line_start:start].strip()
        if rest and starts_line:
            start, end = line_start, rest.end()
        elif rest:
            while text[start - 1] in " \t":
                start -= 1
        elif starts_line:
            while text[end:end + 1] in (" ", "\t"):
                end += 1
        self.edits.append((start, end, ""))

    def result(self):
        # An edit inside of a bigger one is moot. Insertions at the same place
        # keep the order they were made in.
        kept = []
        covered_to = -1
        for start, end, new_text in sorted(self.edits, key=lambda edit: (edit[0], edit[0] != edit[1], -edit[1])):
            if start < covered_to:
                continue
            kept.append((start, end, new_text))
            covered_to = max(covered_to, end)
        pieces = []
        position = 0
        for start, end, new_text in kept:
            pieces += [self.text[position:start], new_text]
            position = end
        return "".join(pieces) + self.text[position:]


LUA_TOKEN = re.compile(
    r"""(?P<skip>\s+|--\[(?P<ceq>=*)\[.*?(?:\](?P=ceq)\]|\Z)|--[^\n]*|\A\#[^\n]*)
    |(?P<string>\[(?P<seq>=*)\[.*?\](?P=seq)\]|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*')
    |(?P<name>[A-Za-z_]\w*)
    |(?P<number>0[xX][\da-fA-F]+|(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)
    |(?P<op>\.\.\.|\.\.|==|~=|<=|>=|.)""",
    re.S | re.X,
)
LUA_KEYWORDS = set("and break do else elseif end false for function goto if in local nil not or repeat return then true until while".split())
BINARY_OPERATORS = set("+ - * / % ^ .. == ~= < > <= >= and or".split())
BRACKETS = {"(": ")", "[": "]", "{": "}"}


class LuaFile:
    """The tokens of a Lua script, without its comments."""

    def __init__(self, text):
        self.text = text
        self.kinds = []
        self.tokens = []
        self.starts = []
        self.ends = []
        for match in LUA_TOKEN.finditer(text):
            kind = match.lastgroup if match.lastgroup not in ("ceq", "seq") else ("skip" if match["skip"] else "string")
            if kind == "skip":
                continue
            self.kinds.append("keyword" if kind == "name" and match[0] in LUA_KEYWORDS else kind)
            self.tokens.append(match[0])
            self.starts.append(match.start())
            self.ends.append(match.end())

    def token(self, index):
        return self.tokens[index] if 0 <= index < len(self.tokens) else ""

    def kind(self, index):
        return self.kinds[index] if 0 <= index < len(self.tokens) else ""

    def close_of(self, index):
        """Finds the bracket that closes the one at the index, or None."""
        opening, closing = self.tokens[index], BRACKETS[self.tokens[index]]
        depth = 0
        for i in range(index, len(self.tokens)):
            if self.kinds[i] == "op":
                depth += (self.tokens[i] == opening) - (self.tokens[i] == closing)
                if depth == 0:
                    return i
        return None

    def open_of(self, index):
        """Finds the bracket that the one at the index closes, or None."""
        closing = self.tokens[index]
        opening = next(key for key, value in BRACKETS.items() if value == closing)
        depth = 0
        for i in range(index, -1, -1):
            if self.kinds[i] == "op":
                depth += (self.tokens[i] == closing) - (self.tokens[i] == opening)
                if depth == 0:
                    return i
        return None

    def function_end(self, index):
        """Finds the end keyword of the function keyword at the index, or None."""
        depth = 0
        for i in range(index, len(self.tokens)):
            if self.kinds[i] == "keyword":
                depth += self.tokens[i] in ("function", "do", "if", "repeat")
                depth -= self.tokens[i] in ("end", "until")
                if depth == 0:
                    return i
        return None

    def arguments(self, open_index):
        """Gets the first and last token of each argument, and the closing bracket."""
        close = self.close_of(open_index)
        if close is None:
            return None, None
        arguments = []
        first = i = open_index + 1
        while i < close:
            if self.kinds[i] == "op" and self.tokens[i] in BRACKETS:
                i = self.close_of(i)
            elif self.tokens[i] == "function" and self.kinds[i] == "keyword":
                i = self.function_end(i)
            elif self.tokens[i] == "," and self.kinds[i] == "op":
                arguments.append((first, i - 1))
                first = i + 1
            if i is None:
                return None, None
            i += 1
        if first < close:
            arguments.append((first, close - 1))
        return arguments, close

    def expression_end(self, index):
        """Finds the last token of the expression starting at the index, or None."""
        i = index
        while True:
            while self.token(i) in ("-", "not", "#") and self.kind(i) != "string":
                i += 1
            kind, token = self.kind(i), self.token(i)
            callable_value = False
            if kind == "name":
                callable_value = True
            elif token == "(" and kind == "op":
                i = self.close_of(i)
                callable_value = True
            elif token == "{" and kind == "op":
                i = self.close_of(i)
            elif token == "function" and kind == "keyword":
                i = self.function_end(i)
            elif kind not in ("string", "number") and token not in ("nil", "true", "false", "..."):
                return None
            if i is None:
                return None
            while callable_value:
                kind, token = self.kind(i + 1), self.token(i + 1)
                if kind == "op" and token in (".", ":"):
                    i += 2
                elif kind == "op" and token in BRACKETS:
                    i = self.close_of(i + 1)
                    if i is None:
                        return None
                elif kind == "string":
                    i += 1
                else:
                    break
            if self.kind(i + 1) == "string" or self.token(i + 1) not in BINARY_OPERATORS:
                return i
            i += 2

    def chain_start(self, index):
        """Finds the start of what the . or : at the index is used on, or None."""
        i = index - 1
        while i >= 0:
            if self.kinds[i] == "op" and self.tokens[i] in (")", "]"):
                i = self.open_of(i)
                if i is None:
                    return None
                if self.kind(i - 1) == "name" or (self.kind(i - 1) == "op" and self.token(i - 1) in (")", "]")):
                    i -= 1
                    continue
                return i
            if self.kinds[i] != "name":
                return None
            if self.kind(i - 1) == "op" and self.token(i - 1) in (".", ":"):
                i -= 2
                continue
            return i
        return None

    def string_value(self, first, last):
        """Gets the value of an expression if it's just a plain string, or None."""
        if first != last or self.kinds[first] != "string" or self.tokens[first][0] == "[":
            return None
        return self.tokens[first][1:-1].replace("\\\\", "\\")

    def number_value(self, first, last):
        """Gets the value of an expression if it's just a number, or None."""
        text = "".join(self.tokens[first:last + 1])
        return float(text) if re.fullmatch(r"-?(\d+\.?\d*|\.\d+)", text) else None

    def source(self, first, last):
        return self.text[self.starts[first]:self.ends[last]]


INI_COMMENT = re.compile(r"/\*|\*/|//[^\r\n]*")
INI_PROPERTY = re.compile(r"([ \t]*)([^=\r\n]*?)[ \t]*=[ \t]*([^\t\r\n]*)")


class IniLine:
    def __init__(self, number, start, end, text):
        self.number = number
        self.start = start
        self.end = end
        match = INI_PROPERTY.match(text, start, end)
        self.name = match[2].strip() if match else ""
        self.indent = match[1].count("\t") if match else 0
        self.indentation = match[1] if match else ""
        self.name_start = match.start(2) if match else start
        self.value_start = match.start(3) if match else end
        value = match[3] if match else ""
        comment = value.find("//")
        self.value = (value[:comment] if comment >= 0 else value).rstrip()


def read_ini_lines(text):
    """Gets the lines of an INI that aren't commented out. Blocks can nest."""
    lines = []
    depth = 0
    position = 0
    for number, line in enumerate(text.splitlines(keepends=True) if "\x0b" not in text else re.findall(r"[^\n]*\n|[^\n]+", text), 1):
        end = position + len(line)
        starts_in_comment = depth > 0
        for match in INI_COMMENT.finditer(line):
            if match[0] == "/*":
                depth += 1
            elif match[0] == "*/":
                depth = max(0, depth - 1)
        if not starts_in_comment and line.strip() and not line.lstrip().startswith(("//", "/*")):
            lines.append(IniLine(number, position, end, text))
        position = end
    return lines


def sound_property_of(parents):
    """Gets the property that a sound inside of these properties is for, if any."""
    return next((line for line in reversed(parents) if line.name.endswith("Sound") and not line.name.startswith("Add")), None)


def split_number(name):
    """Splits a name like Shot2 into what comes before the number, and that."""
    base_name = name.rstrip("0123456789")
    return base_name, int(name[len(base_name):] or 1)


def pick_variation(files, number):
    """Gets the file with the given number, or the lowest one if there's none."""
    numbers = {split_number(Path(file).stem)[1]: file for file in files}
    return numbers.get(number, numbers[min(numbers)])


class GameFiles:
    """Looks up the files that mods refer to by their path within a module."""

    def __init__(self, root):
        self.folders = [root / "Data", root / "Mods"]
        self.listings = {}
        self.data_areas = None
        self.module_files = {}
        self.module_sounds = {}
        self.lock = threading.Lock()

    def listing(self, folder):
        if folder not in self.listings:
            try:
                self.listings[folder] = {name.lower(): name for name in os.listdir(folder)}
            except OSError:
                self.listings[folder] = {}
        return self.listings[folder]

    def find(self, path):
        """Gets the path as it's spelled on disk, and where that is, or None."""
        parts = re.split(r"[/\\]+", path)
        for base in self.folders:
            names = self.spelled_on_disk(base, parts)
            if names is not None:
                return "/".join(names), base.joinpath(*names)
        return None

    def spelled_on_disk(self, base, parts):
        names = []
        for part in parts:
            name = self.listing(base.joinpath(*names)).get(part.lower())
            if name is None:
                return None
            names.append(name)
        return names

    def split_vanilla_path(self, path):
        """Gets the folders, name and type of a path to a file in one of the
        game's own modules, or None if it's anything else."""
        *folders, file_name = re.split(r"[/\\]+", path)
        if folders and folders[0].lower() == "data":
            del folders[0]
        name, file_type = os.path.splitext(file_name)
        if not folders or "%" in path or file_type.lower() not in FILE_TYPES or folders[0].lower() not in self.listing(self.folders[0]):
            return None
        return folders, name, file_type.lower()

    def is_missing_vanilla_file(self, path):
        """Checks if a path is to a file that the game's own modules don't have."""
        split_path = self.split_vanilla_path(path)
        if split_path is None:
            return False
        folders, name, file_type = split_path
        folders = self.spelled_on_disk(self.folders[0], folders)
        if folders is None:
            return True
        listing = self.listing(self.folders[0].joinpath(*folders))
        # Animations are referred to without the number of the frame.
        names = [name, name + "000"] if file_type in IMAGE_TYPES else [name]
        return not any((name + ending).lower() in listing for name in names for ending in FILE_TYPES[file_type])

    def find_replacement(self, path, sound_property=""):
        """Finds what the game has now in place of a file that's missing, or None.

        The property is the one that a sound is for, such as FireSound.
        """
        folders, name, file_type = self.split_vanilla_path(path)
        replacement = REPLACED_FILES.get("/".join(folders + [name + file_type]).lower())
        if replacement:
            return replacement
        if file_type == ".ini":
            # The game's modules load all of their INIs before any mod does.
            return None
        files = self.files_of_module(folders[0])
        if file_type in SOUND_TYPES:
            # Sounds often get split into several numbered variations.
            folder = "/".join(folders).lower()
            base_name, number = split_number(name.lower())
            in_folder = [file for named in files.values() for file in named if file.lower().rpartition("/")[0] == folder]
            variations = [file for file in in_folder if file.lower().endswith(SOUND_TYPES) and split_number(Path(file).stem.lower())[0] == base_name]
            if variations:
                return pick_variation(variations, number)
            # Otherwise use what the game now does for the same purpose, going by
            # the missing sound's name first, as mods may use it for other things.
            uses = self.sounds_of_module(folders[0]).get(folder, {})
            named_after = min((use for use in uses if len(base_name) > 2 and base_name in use), key=len, default="")
            for purpose in (named_after, sound_property.lower()):
                # Sounds can be layered, with the main one first. If things in
                # the game use different ones, there's no telling which fits.
                main_sounds = {split_number(Path(sounds[0]).stem)[0] for sounds in uses.get(purpose, {}).values()}
                if len(main_sounds) == 1:
                    sounds = [sound for sounds in uses[purpose].values() for sound in sounds]
                    return pick_variation([sound for sound in sounds if split_number(Path(sound).stem)[0] in main_sounds], number)
        # Failing that, it may have been moved to another folder.
        same_name = [file for ending in FILE_TYPES[file_type] for file in files.get(name.lower() + ending, [])]
        return same_name[0] if len(same_name) == 1 else None

    def files_of_module(self, module):
        """Gets the paths of all files in one of the game's modules, by name."""
        with self.lock:
            if module.lower() not in self.module_files:
                files = {}
                data_folder = self.folders[0]
                for folder, _, names in os.walk(data_folder / self.listing(data_folder)[module.lower()]):
                    for name in sorted(names):
                        files.setdefault(name.lower(), []).append((Path(folder) / name).relative_to(data_folder).as_posix())
                self.module_files[module.lower()] = files
            return self.module_files[module.lower()]

    def sounds_of_module(self, module):
        """Gets the sounds that one of the game's modules uses, by the folder
        that they're in, the property they're for, and where that property is."""
        files = self.files_of_module(module)
        with self.lock:
            if module.lower() not in self.module_sounds:
                sounds = {}
                for path in sorted(path for name, paths in files.items() if name.endswith(".ini") for path in paths):
                    parents = []
                    for line in read_ini_lines(decode((self.folders[0] / path).read_bytes())):
                        while parents and parents[-1].indent >= line.indent:
                            parents.pop()
                        sound_property = sound_property_of(parents)
                        if sound_property and line.value.lower().endswith(SOUND_TYPES) and self.find(line.value):
                            sound = self.find(line.value)[0]
                            uses = sounds.setdefault(sound.lower().rpartition("/")[0], {}).setdefault(sound_property.name.lower(), {})
                            uses.setdefault((path, sound_property.number), []).append(sound)
                        parents.append(line)
                self.module_sounds[module.lower()] = sounds
            return self.module_sounds[module.lower()]

    def vanilla_areas(self, script_path):
        """Gets the areas that vanilla activities using a vanilla script require."""
        if self.data_areas is None:
            # Only set once it's complete, as other threads may be using it.
            data_areas = {}
            for path in self.folders[0].glob("*.rte/**/*.ini"):
                text = decode(path.read_bytes())
                if "AddRequiredArea" not in text:
                    continue
                script = ""
                for line in read_ini_lines(text):
                    if line.indent == 0:
                        script = ""
                    elif line.name == "ScriptPath":
                        script = line.value.lower()
                    elif line.name == "AddRequiredArea" and script:
                        data_areas.setdefault(script, []).append(line.value)
            self.data_areas = data_areas
        return list(dict.fromkeys(self.data_areas.get(script_path.lower(), [])))


class ModUpdater:
    def __init__(self, folder, game_files):
        self.folder = folder
        self.name = folder.name
        self.game_files = game_files
        self.changes = []
        self.notes = []
        self.old_texts = {}
        self.new_texts = {}
        self.songs = {}
        self.areas = {}

    def changed(self, what, path, line, detail=""):
        self.changes.append((what, path, line, detail))

    def note(self, path, line, message):
        self.notes.append((path, line, message))

    def read_version(self):
        """Gets the text of the version the mod supports, or None if there's none."""
        index_name = self.game_files.listing(self.folder).get("index.ini")
        if index_name is None:
            return None
        self.index_path = index_name
        for line in read_ini_lines(decode((self.folder / index_name).read_bytes())):
            if line.name == "SupportedGameVersion":
                return line.value
        return ""

    def update(self):
        paths = [path for path in self.folder.rglob("*") if path.suffix.lower() in (".ini", ".lua")]
        for path in sorted(paths):
            self.old_texts[path.relative_to(self.folder).as_posix()] = decode(path.read_bytes())
        self.scripts = {path: LuaFile(text) for path, text in self.old_texts.items() if path.lower().endswith(".lua")}
        self.ini_lines = {path: read_ini_lines(text) for path, text in self.old_texts.items() if path.lower().endswith(".ini")}
        self.loaded_inis = self.find_loaded_inis()
        self.defined_presets = {line.value for lines in self.ini_lines.values() for line in lines if line.name == "PresetName"}
        self.inspect_scripts()

        for path, script in self.scripts.items():
            self.new_texts[path] = self.update_script(path, script)
        for path, lines in self.ini_lines.items():
            self.new_texts[path] = self.update_ini(path, self.old_texts[path], lines)
        if self.songs:
            self.new_texts[MUSIC_FILE] = self.make_music_file()
        self.new_texts = {path: text for path, text in self.new_texts.items() if text != self.old_texts.get(path)}

    def find_loaded_inis(self):
        """Finds the INIs that the game reads. Many mods have others left over,
        which aren't worth reporting missing files in."""
        paths = {path.lower(): path for path in self.ini_lines}
        loaded = set()
        pending = ["index.ini", "mergedindex.ini"]
        while pending:
            path = paths.get(pending.pop())
            if path is None or path in loaded:
                continue
            loaded.add(path)
            for line in self.ini_lines[path]:
                if line.name == "IncludeFile":
                    module, _, included = re.sub(r"[/\\]+", "/", line.value.lower()).removeprefix("mods/").partition("/")
                    if module == self.name.lower():
                        pending.append(included)
        return loaded

    def find_replaced_preset(self, name, module=""):
        """Finds what to use instead of a preset that the game's own modules used
        to have, or None if the name isn't that of one."""
        prefix, slash, preset = name.rpartition("/")
        module = prefix or module
        if not module and preset in self.defined_presets:
            return None
        for vanilla_module, presets in REPLACED_PRESETS.items():
            if preset in presets and module.lower() in ("", vanilla_module.lower()):
                return prefix + slash + presets[preset]
        return None

    def inspect_scripts(self):
        """Finds what the mod defines by itself, which then mustn't be renamed."""
        strings = {}
        for path, script in self.scripts.items():
            for kind, token in zip(script.kinds, script.tokens):
                if kind == "string":
                    strings.setdefault(token.strip("\"'").replace("\\", "/").lower(), set()).add(path)
        self.defined = set()
        self.needs_music_reset = False
        for path, script in self.scripts.items():
            # A script defining AI functions only matters if something loads it.
            stem = path[:-4].lower()
            loaded = any((text.endswith(stem) or text.endswith(stem + ".lua")) and users != {path} for text, users in strings.items() if text)
            for i, token in enumerate(script.tokens):
                if token == "function" and script.kind(i + 1) == "name" and script.token(i + 2) in (".", ":"):
                    owner, name = script.token(i + 1), script.token(i + 3)
                    if (owner, name) not in MOVED_AI_FUNCTIONS or loaded:
                        self.defined.add((owner, name))
                elif token == "AudioMan" and script.token(i + 2) in ("PlayMusic", "QueueMusicStream"):
                    path_token = script.token(i + 4).strip("\"'").replace("\\\\", "/").lower()
                    loops = "".join(script.tokens[i + 6:i + 8])
                    if path_token not in VANILLA_SONGS or (script.token(i + 2) == "PlayMusic" and not loops.startswith("-1") and not self.is_followed_by_queue(script, i)):
                        self.needs_music_reset = True
        self.defined_methods = {name for _, name in self.defined}

    @staticmethod
    def is_followed_by_queue(script, index):
        """Checks if the AudioMan call at the index is followed by queueing more."""
        while True:
            close = script.close_of(index + 3) if script.token(index + 3) == "(" else None
            if close is None:
                return False
            index = close + 1
            if script.token(index) == ";":
                index += 1
            if script.token(index) != "AudioMan" or script.token(index + 2) not in QUEUE_METHODS:
                return False
            if script.token(index + 2) == "QueueMusicStream":
                return True

    def update_script(self, path, script):
        self.edits = Edits(script.text)
        self.lines = LineIndex(script.text)
        self.path = path
        self.script = script
        self.needs_music_helper = False
        self.needs_shared_behaviors = False
        for i, (kind, token) in enumerate(zip(script.kinds, script.tokens)):
            if kind == "name":
                self.update_name(i, token)
            elif kind == "string":
                self.update_string(i, token)
        text = self.edits.result()

        newline = "\r\n" if "\r\n" in script.text else "\n"
        header = ""
        if self.needs_shared_behaviors and "AI/SharedBehaviors" not in text:
            header += 'require("AI/SharedBehaviors")\n'
        if self.needs_music_helper:
            header += MUSIC_HELPER
        if header:
            mark = "\ufeff" if text.startswith("\ufeff") else ""
            text = mark + header.replace("\n", newline) + text[len(mark):]
        return text

    def script_changed(self, what, index, detail=""):
        self.changed(what, self.path, self.lines.line_of(self.script.starts[index]), detail)

    def script_note(self, index, message):
        self.note(self.path, self.lines.line_of(self.script.starts[index]), message)

    def replace_tokens(self, first, last, new_text):
        self.edits.replace(self.script.starts[first], self.script.ends[last], new_text)

    def update_name(self, i, token):
        script = self.script
        previous, following = script.token(i - 1), script.token(i + 1)
        is_member = previous in (".", ":") and script.kind(i - 1) == "op"
        is_method_call = previous == ":" and following == "("
        is_definition = script.token(i - 3) == "function"

        if is_definition and token == "SceneTest" and is_member:
            self.update_scene_test(i)
        elif is_definition:
            return
        elif token == "AudioMan" and following == ":":
            self.update_music(i)
        elif is_method_call and token in RENAMED_METHODS and token not in self.defined_methods:
            self.replace_tokens(i, i, RENAMED_METHODS[token])
            self.script_changed("Renamed functions", i, f"{token} -> {RENAMED_METHODS[token]}")
        elif is_method_call and token in ("CalculatePath", "CalculatePathAsync") and token not in self.defined_methods:
            self.update_pathing(i)
        elif is_method_call and token in ("GetLimbPathSpeed", "SetLimbPathSpeed") and token not in self.defined_methods:
            self.update_limb_speed(i)
        elif is_method_call and token in ("IsState", "SetState") and token not in self.defined_methods:
            number = script.token(i + 2)
            if number in OLD_CONTROL_STATES and script.token(i + 3) in (",", ")"):
                self.replace_tokens(i + 2, i + 2, OLD_CONTROL_STATES[number])
                self.script_changed("Controller states given as numbers", i, f"{number} -> {OLD_CONTROL_STATES[number]}")
        elif previous == "." and is_member and token == "LimbPathPushForce":
            self.update_property(i, ":GetLimbPathPushForce(Actor.WALK)", ":SetLimbPathPushForce(Actor.WALK, ", False)
        elif previous == "." and is_member and token == "MaxCrouchRotation":
            self.update_property(i, ":GetRotAngleTarget(Actor.CROUCH)", ":SetRotAngleTarget(Actor.CROUCH, ", True)
        elif previous == "." and is_member and token == "TravelSpeedMultiplier":
            self.replace_tokens(i, i, "BaseTravelSpeedMultiplier")
            self.script_changed("Renamed properties", i, "TravelSpeedMultiplier -> BaseTravelSpeedMultiplier")
        elif token == "CROUCH" and previous == "." and script.token(i - 2) in ("Actor", "AHuman", "ACrab"):
            self.replace_tokens(i - 2, i, "Actor.PRONE")
            self.script_changed("Crouch movement state that meant prone", i)
        elif is_member and previous == "." and (script.token(i - 2), token) in MOVED_AI_FUNCTIONS and script.token(i - 3) not in (".", ":"):
            if (script.token(i - 2), token) not in self.defined:
                self.replace_tokens(i - 2, i - 2, "SharedBehaviors")
                self.needs_shared_behaviors = True
                self.script_changed("AI functions that moved to SharedBehaviors", i, f"{script.token(i - 2)}.{token}")
        elif is_member and previous == "." and script.token(i - 2) == "Key" and token in REMOVED_KEYS:
            self.script_note(i, f"Key.{token} no longer exists.")
        elif token == "SceneLayer" and not is_member:
            self.replace_tokens(i, i, "StaticSceneLayer")
            self.script_changed("Renamed classes", i, "SceneLayer -> StaticSceneLayer")
        elif "ACDropship" in token and not is_member and following == "(":
            self.replace_tokens(i, i, token.replace("ACDropship", "ACDropShip"))
            self.script_changed("ACDropship typos", i)
        elif token in ("OriginalDoFile", "OriginalLoadFile", "OriginalRequire") and not is_member:
            self.script_note(i, f"{token} can't be used by scripts anymore.")

    def update_string(self, i, token):
        value = token[1:-1]
        script = self.script
        replaced_preset = None
        if script.token(i - 1) == "(" and script.token(i - 2).startswith("Create"):
            module = script.token(i + 2)[1:-1] if script.token(i + 1) == "," and script.kind(i + 2) == "string" else ""
            replaced_preset = self.find_replaced_preset(value, module)
        if value == "ACDropship":
            self.replace_tokens(i, i, token.replace("ACDropship", "ACDropShip"))
            self.script_changed("ACDropship typos", i)
        elif replaced_preset:
            self.replace_tokens(i, i, token[0] + replaced_preset + token[0])
            self.script_changed("Vanilla content that was replaced", i, f"{value} -> {replaced_preset}")
        elif self.game_files.is_missing_vanilla_file(value):
            replacement = self.game_files.find_replacement(value)
            if replacement:
                self.replace_tokens(i, i, token[0] + replacement + token[0])
                self.script_changed("Vanilla content that was replaced", i, f"{value} -> {replacement}")
            else:
                self.script_note(i, f"{value} doesn't exist.")

    def update_pathing(self, i):
        script = self.script
        arguments, _ = script.arguments(i + 1)
        position = 2 if script.tokens[i] == "CalculatePath" else 3
        if arguments is None or len(arguments) <= position:
            self.script_note(i, f"Couldn't make sense of the arguments of {script.tokens[i]}. Its movePathToGround argument is now jumpHeight.")
            return
        first, last = arguments[position]
        if first == last and script.tokens[first] in ("true", "false", "nil"):
            self.replace_tokens(first, last, "GetPathFindingFlyingJumpHeight()")
            self.script_changed("Pathfinding calls", i)
            if script.tokens[first] == "true":
                self.script_note(i, "This path used to be moved to the ground, which pathfinding doesn't do anymore. Consider passing the actor's JumpHeight.")
        elif script.kinds[first] != "number" and "JumpHeight" not in script.source(first, last):
            self.script_note(i, f"{script.tokens[i]} now takes a jump height in metres where it's given \"{script.source(first, last)}\".")

    def update_limb_speed(self, i):
        # These used to take whether to use the slow, normal or fast speed for
        # walking. Now there's one speed for each way of moving.
        script = self.script
        arguments, close = script.arguments(i + 1)
        speed = script.number_value(*arguments[0]) if arguments else None
        getting = script.tokens[i] == "GetLimbPathSpeed"
        if speed not in (0, 1, 2):
            self.script_note(i, f"{script.tokens[i]} is gone. Use {script.tokens[i][:3]}LimbPathTravelSpeed, which takes a movement state.")
            return
        if speed == 0 and not getting:
            start = script.chain_start(i - 1)
            if start is None:
                self.script_note(i, "Setting the slow walking speed doesn't do anything anymore, so this should be removed.")
                return
            self.edits.delete_statement(script.starts[start], script.ends[close])
            self.script_changed("Limb path speeds", i, "removed setting the slow speed")
            return
        self.replace_tokens(i, i, script.tokens[i].replace("PathSpeed", "PathTravelSpeed"))
        self.replace_tokens(*arguments[0], "Actor.RUN" if speed == 2 else "Actor.WALK")
        self.script_changed("Limb path speeds", i)

    def update_property(self, i, getter, setter, negate):
        """Turns a property that's gone into calls to the functions replacing it."""
        script = self.script
        start = script.chain_start(i - 1)
        if script.token(i + 1) != "=":
            self.replace_tokens(i - 1, i, getter + (")" if negate else ""))
            if negate:
                if start is None:
                    self.script_note(i, f"{script.tokens[i]} is gone.")
                    return
                self.edits.replace(script.starts[start], script.starts[start], "(-")
        else:
            end = script.expression_end(i + 2)
            if end is None or start is None or script.token(start - 1) == "," or script.token(end + 1) == ",":
                self.script_note(i, f"{script.tokens[i]} is gone, and this assignment is too complicated to convert.")
                return
            self.edits.replace(script.starts[i - 1], script.starts[i + 2], setter + ("-(" if negate else ""))
            self.edits.replace(script.ends[end], script.ends[end], "))" if negate else ")")
        self.script_changed("Properties that became functions", i, script.tokens[i])

    def update_scene_test(self, i):
        """Makes a SceneTest into an IsCompatibleScene.

        A SceneTest rejected the scene by clearing the TestScene global. Having
        that be the argument means that the body can stay the way it was.
        """
        script = self.script
        close = script.close_of(i + 1)
        end = script.function_end(i - 3)
        if close is None or end is None:
            self.script_note(i, "SceneTest is gone. Use IsCompatibleScene(scene), which returns whether the scene is fine.")
            return
        self.replace_tokens(i, i, "IsCompatibleScene")
        self.edits.replace(script.ends[i + 1], script.starts[close], "TestScene")
        j = close + 1
        while j < end:
            if script.tokens[j] == "function" and script.kinds[j] == "keyword":
                j = script.function_end(j)
            elif script.tokens[j] == "return" and script.token(j + 1) in ("end", "else", "elseif", "until", ";"):
                self.replace_tokens(j, j, "return TestScene ~= nil")
            j += 1
        if script.tokens[end - 1] != "return" and script.tokens[end - 2] != "return":
            line_start = script.text.rfind("\n", 0, script.starts[end]) + 1
            indentation = script.text[line_start:script.starts[end]]
            if indentation.strip() == "" and line_start > script.ends[close]:
                newline = "\r\n" if script.text[:line_start].endswith("\r\n") else "\n"
                self.edits.replace(line_start, line_start, f"{indentation}\treturn TestScene ~= nil;{newline}")
            else:
                self.edits.replace(script.starts[end], script.starts[end], "return TestScene ~= nil; ")
        self.script_changed("SceneTest functions", i)

    def update_music(self, i):
        script = self.script
        method = script.token(i + 2)
        if method in REMOVED_AUDIOMAN:
            self.script_note(i, f"AudioMan:{method} is gone, and MusicMan has nothing like it.")
            return
        if method not in QUEUE_METHODS | {"PlayMusic", "StopMusic"} or script.token(i + 3) != "(":
            return
        arguments, close = script.arguments(i + 3)
        if arguments is None or (method in ("PlayMusic", "QueueMusicStream") and not arguments):
            self.script_note(i, f"Couldn't make sense of the arguments of AudioMan:{method}, which is gone.")
            return
        start, end = script.starts[i], script.ends[close]

        if method == "StopMusic":
            self.edits.replace(start, end, "MusicMan:ResetMusicState()")
        elif method in ("ClearMusicQueue", "QueueSilence"):
            self.edits.delete_statement(start, end)
        else:
            queued = method == "QueueMusicStream"
            followed = not queued and self.is_followed_by_queue(script, i)
            if queued and self.is_followed_by_queue(script, i):
                self.script_note(i, "Only the last of several queued songs gets played now. Put them in one DynamicSong to play them all.")
            loops = script.number_value(*arguments[1]) if len(arguments) > 1 else (-1 if queued else 0)
            volume = script.number_value(*arguments[2]) if len(arguments) > 2 else -1
            file_path = script.string_value(*arguments[0])
            if len(arguments) > 2 and "AudioMan.MusicVolume" in script.source(*arguments[2]):
                volume = -1
            if file_path is None or loops is None or volume is None or self.is_from_other_mod(file_path):
                self.update_unknown_music(i, arguments, start, end, queued)
            else:
                self.update_known_music(i, file_path, int(loops), volume, start, end, queued, followed)
        self.script_changed("Music calls", i, method)

    def is_from_other_mod(self, file_path):
        """Checks if a file belongs to another mod. That one may not be installed,
        and the game doesn't start if an INI has a song that doesn't exist."""
        module = re.split(r"[/\\]+", file_path)[0].lower()
        return module.endswith(".rte") and module != self.name.lower() and module not in self.game_files.listing(self.game_files.folders[0])

    def update_unknown_music(self, i, arguments, start, end, queued):
        """Converts playing music that isn't certain to be there, or that only the
        script knows the file of."""
        script = self.script
        self.needs_music_helper = True
        file_path = script.source(*arguments[0])
        if queued:
            self.edits.replace(start, end, f"if not MusicMan:IsMusicPlaying() then PlayMusicFile({file_path}, 0, -1); end")
            self.script_note(i, "This queued a song that only the script knows the file of, or that's from another mod, which can't be done anymore. It now only plays if nothing else is.")
            return
        loops = script.source(*arguments[1]) if len(arguments) > 1 else "0"
        volume = script.source(*arguments[2]) if len(arguments) > 2 else "-1"
        self.edits.replace(start, end, f"PlayMusicFile({file_path}, {loops}, {volume})")

    def update_known_music(self, i, file_path, loops, volume, start, end, queued, followed):
        plays_once = not queued and not followed and loops >= 0
        song = VANILLA_SONGS.get(file_path.replace("\\", "/").lower())
        if song is None or (plays_once and loops > 1):
            song = self.add_song(file_path, loops if plays_once and loops > 1 else 0, volume)
        if song is None:
            self.edits.delete_statement(start, end)
            self.script_note(i, f"Removed playing \"{file_path}\", because there's no such file.")
            return
        if queued:
            self.edits.replace(start, end, f'MusicMan:PlayDynamicSong("{song}")')
            return
        new_text = f'MusicMan:PlayDynamicSong("{song}", "Default", true)'
        if self.needs_music_reset:
            new_text = "MusicMan:ResetMusicState(); " + new_text
        if plays_once:
            # This lets what's playing now finish, but doesn't play more after.
            new_text += "; MusicMan:EndDynamicMusic(false)"
        self.edits.replace(start, end, new_text)

    def add_song(self, file_path, loops, volume):
        """Gets the name of a new DynamicSong that plays the file."""
        found = self.game_files.find(file_path)
        if found is None:
            return None
        volume = volume / 100 if volume > 1 else volume
        key = (found[0], loops, 1 if volume < 0 else volume)
        if key not in self.songs:
            name = f"{self.name[:-4]} Music {Path(found[0]).stem}"
            taken = set(self.songs.values())
            self.songs[key] = next(option for option in [name] + [f"{name} {number}" for number in range(2, 1000)] if option not in taken)
        return self.songs[key]

    def make_music_file(self):
        parts = ["// Added when updating this mod to v7.0, for the music that its scripts play.\n"]
        for (file_path, loops, volume), name in self.songs.items():
            parts.append(f"\nAddDynamicSong = DynamicSong\n\tPresetName = {name}\n\tDefaultSongSection = DynamicSongSection\n"
                         "\t\tAddSoundContainer = SoundContainer\n\t\t\tPriority = 1\n\t\t\tImmobile = 1\n\t\t\tBusRouting = Music\n")
            if loops:
                parts.append(f"\t\t\tLoopSetting = {loops}\n")
            if volume != 1:
                parts.append(f"\t\t\tVolume = {volume:g}\n")
            parts.append(f"\t\t\tAddSound = {file_path}\n")
        return "".join(parts)

    def update_ini(self, path, text, lines):
        edits = Edits(text)
        newline = "\r\n" if "\r\n" in text else "\n"
        is_index = path == self.index_path
        scans_folder = any(line.name == "ScanFolderContents" and line.value == "1" for line in lines)
        parents = []
        # Activities, as their ScriptPath line and the areas they already list.
        activities = []

        for position, line in enumerate(lines):
            if not line.name:
                continue
            while parents and parents[-1].indent >= line.indent:
                parents.pop()
            parent = parents[-1] if parents else None
            value_end = line.value_start + len(line.value)

            if path in self.loaded_inis and self.game_files.is_missing_vanilla_file(line.value):
                self.update_missing_file(edits, path, text, lines, position, parents)
            parents.append(line)

            if line.name == "SupportedGameVersion" and is_index:
                edits.replace(line.value_start, value_end, NEW_VERSION)
                self.changed("Supported game version", path, line.number, f"{line.value} -> {NEW_VERSION}")
                if self.songs and not scans_folder:
                    edits.replace(line.start, line.start, f"{line.indentation}IncludeFile = {self.name}/{MUSIC_FILE}{newline}")
            elif line.name == "MaxCrouchRotation":
                # The angle is applied the other way around now.
                try:
                    angle = -float(line.value)
                except ValueError:
                    self.note(path, line.number, "MaxCrouchRotation is gone. Use CrouchRotAngleTarget, which goes the other way around.")
                    continue
                edits.replace(line.name_start, value_end, f"CrouchRotAngleTarget = {angle:g}")
                self.changed("Renamed properties", path, line.number, "MaxCrouchRotation -> CrouchRotAngleTarget")
            elif line.name == "TravelSpeedMultiplier":
                edits.replace(line.name_start, line.name_start + len(line.name), "BaseTravelSpeedMultiplier")
                self.changed("Renamed properties", path, line.number, "TravelSpeedMultiplier -> BaseTravelSpeedMultiplier")
            elif line.value == "ACDropship":
                edits.replace(line.value_start, value_end, "ACDropShip")
                self.changed("ACDropship typos", path, line.number)
            elif line.value == "GATutorial":
                self.comment_out(edits, text, lines, position)
                self.changed("GATutorial activities, commented out", path, line.number)
            elif line.name == "CopyOf" and self.find_replaced_preset(line.value):
                replaced_preset = self.find_replaced_preset(line.value)
                edits.replace(line.value_start, value_end, replaced_preset)
                self.changed("Vanilla content that was replaced", path, line.number, f"{line.value} -> {replaced_preset}")
            elif line.name == "ScriptPath" and parent and parent.value == "GAScripted":
                activities.append((line, parent, set()))
            elif line.name == "AddRequiredArea" and activities and activities[-1][1] is parent:
                activities[-1][2].add(line.value)

        for line, _, listed in activities:
            missing = [area for area in self.required_areas(line.value) if area not in listed]
            if missing:
                line_break = "" if text[:line.end].endswith("\n") else newline
                added = "".join(f"{line.indentation}AddRequiredArea = {area}{newline}" for area in missing)
                edits.replace(line.end, line.end, line_break + added)
                self.changed("Areas that activities require", path, line.number, ", ".join(missing))
        return edits.result()

    def update_missing_file(self, edits, path, text, lines, position, parents):
        """Replaces the path of a vanilla file that's gone, or if there's nothing
        to replace it with, comments out what uses it if that's safe to do."""
        line = lines[position]
        sound_property = sound_property_of(parents)
        replacement = self.game_files.find_replacement(line.value, sound_property.name if sound_property else "")
        if replacement:
            edits.replace(line.value_start, line.value_start + len(line.value), replacement)
            self.changed("Vanilla content that was replaced", path, line.number, f"{line.value} -> {replacement}")
            return
        parent = parents[-1] if parents else None
        if line.name == "AddSound" or line.name == "IncludeFile" or (line.name == "ScriptPath" and parent and parent.value != "GAScripted"):
            self.comment_out(edits, text, lines, position)
        elif parent and parent.name == "AddSound":
            self.comment_out(edits, text, lines, lines.index(parent))
        else:
            self.note(path, line.number, f"{line.value} doesn't exist.")
            return
        self.changed("Vanilla content that's gone, commented out", path, line.number, line.value)

    @staticmethod
    def comment_out(edits, text, lines, position):
        """Comments out a property, along with everything that belongs to it."""
        indent = lines[position].indent
        for i in range(position, len(lines)):
            if i > position and lines[i].indent <= indent:
                break
            edits.replace(lines[i].start, lines[i].start, "// ")

    def required_areas(self, script_path):
        """Finds the areas that the game used to require because of a script.

        It looked for the areas that the script gets, other than with
        GetOptionalArea, which is why this has to look at the original script.
        """
        if script_path not in self.areas:
            module, _, path = script_path.replace("\\", "/").partition("/")
            script = next((script for name, script in self.scripts.items() if name.lower() == path.lower()), None)
            areas = []
            if module.lower() != self.name.lower():
                areas = self.game_files.vanilla_areas(script_path)
            elif script:
                for i, token in enumerate(script.tokens):
                    if token == "GetArea" and script.token(i - 1) == ":" and script.token(i + 2)[:1] == '"' and script.token(i + 3) == ")":
                        areas.append(script.token(i + 2)[1:-1])
            self.areas[script_path] = [area for area in dict.fromkeys(areas) if area]
        return self.areas[script_path]


def write_changes(updater, backup_folder):
    """Backs up what's about to change, then writes the new files.

    The index goes last, as it having the new version is what marks the mod as
    updated. If this gets interrupted, the mod gets updated again next time.
    """
    for path in updater.new_texts:
        if path in updater.old_texts:
            backup_path = backup_folder / updater.name / path
            backup_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(updater.folder / path, backup_path)
    for path in sorted(updater.new_texts, key=lambda path: path == updater.index_path):
        target = updater.folder / path
        temporary = target.with_name(target.name + ".updating")
        temporary.write_bytes(encode(updater.new_texts[path]))
        os.replace(temporary, target)


def print_diff(updater):
    for path, new_text in updater.new_texts.items():
        old_lines = updater.old_texts.get(path, "").splitlines()
        name = f"{updater.name}/{path}"
        for line in difflib.unified_diff(old_lines, new_text.splitlines(), name, name, lineterm="", n=1):
            print(line)


def parse_arguments():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mods", nargs="*", metavar="MOD", help="the folder names of the mods to update, or all of them by default")
    parser.add_argument("--apply", action="store_true", help="change the mods, instead of only reporting what would change")
    parser.add_argument("--verbose", action="store_true", help="list every change instead of just how many there are")
    parser.add_argument("--diff", action="store_true", help="show the changes to each file")
    parser.add_argument("--game-folder", type=Path, default=Path.cwd(), help="the folder with the game's Data and Mods folders in it")
    return parser.parse_args()


def main():
    arguments = parse_arguments()
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding="utf-8", errors="replace")
    mods_folder = arguments.game_folder / "Mods"
    if not mods_folder.is_dir() or not (arguments.game_folder / "Data" / "Base.rte").is_dir():
        sys.exit(f"There's no Data/Base.rte and Mods in {arguments.game_folder}. Run this from the game's folder, or use --game-folder.")

    folders = sorted((path for path in mods_folder.iterdir() if path.is_dir() and path.name.endswith(".rte")), key=lambda path: path.name.lower())
    if arguments.mods:
        wanted = {name.lower().removesuffix(".rte") + ".rte" for name in arguments.mods}
        folders = [path for path in folders if path.name.lower() in wanted]
        missing = wanted - {path.name.lower() for path in folders}
        if missing:
            sys.exit("Couldn't find these mods: " + ", ".join(sorted(missing)))
    zipped = sorted(path.name for path in mods_folder.glob("*.rte.zip"))

    game_files = GameFiles(arguments.game_folder)
    backup_folder = mods_folder / BACKUP_FOLDER / time.strftime("%Y-%m-%d_%H-%M-%S")
    skipped = []
    failed = []

    def process(folder):
        updater = ModUpdater(folder, game_files)
        version = updater.read_version()
        match = re.match(r"(\d+)\.\d+\.\d+", version or "")
        if version is None:
            return updater, "it has no Index.ini"
        if not match:
            return updater, "it doesn't say which game version it supports"
        if int(match[1]) >= 7:
            return updater, "it already supports v7"
        if int(match[1]) < 6:
            return updater, f"it's for v{version}, so it needs to be converted to v6 first"
        updater.update()
        if arguments.apply:
            write_changes(updater, backup_folder)
        return updater, None

    def try_process(folder):
        try:
            return process(folder)
        except Exception as error:  # One broken mod shouldn't stop the others.
            return folder, error

    total = Counter()
    updated = 0
    notes = []
    with ThreadPoolExecutor(8) as executor:
        for updater, problem in executor.map(try_process, folders):
            if isinstance(problem, Exception):
                failed.append(f"{updater.name}: {type(problem).__name__}: {problem}")
                continue
            if problem:
                skipped.append(f"{updater.name}: {problem}")
                continue
            updated += 1
            counts = Counter(what for what, *_ in updater.changes)
            total += counts
            notes += [(updater.name, *note) for note in updater.notes]
            if arguments.verbose:
                print(f"\n{updater.name}")
                for what, path, line, detail in updater.changes:
                    print(f"  {path}:{line}: {what}" + (f" ({detail})" if detail else ""))
            elif set(counts) != {"Supported game version"}:
                print(f"{updater.name}: " + ", ".join(f"{what} ({count})" for what, count in counts.items() if what != "Supported game version"))
            if arguments.diff:
                print_diff(updater)

    print(f"\n{'Updated' if arguments.apply else 'Would update'} {updated} mods:")
    for what, count in total.most_common():
        print(f"  {count:5} {what}")
    if notes:
        print(f"\nNEEDS A LOOK ({len(notes)}):")
        for name, path, line, message in notes:
            print(f"  {name}/{path}:{line}: {message}")
    for title, items in (("Skipped", skipped), ("Skipped because they're zipped. Extract them first", zipped), ("FAILED, and not updated", failed)):
        if items:
            print(f"\n{title} ({len(items)}):")
            for item in items:
                print(f"  {item}")
    if arguments.apply:
        if updated:
            print(f"\nThe original files are in {backup_folder}")
    else:
        print("\nNothing was changed. Use --apply to update the mods.")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
