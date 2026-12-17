using System;
using System.Collections.Generic;
using System.Globalization;
using System.Numerics;

using Oxylus;

namespace SmokeGame;

// drives UI/showcase.rml for `SmokeGame --ui-showcase`, a page to try everything the engine's RmlUi does by hand
public sealed class UiShowcase : SceneBehaviour
{
    sealed class Item(string name, int count)
    {
        public string Name = name;
        public int Count = count;
    }

    static readonly string[] ItemNames = ["potion", "arrow", "torch", "rope", "key", "map", "bread", "gem"];

    UiDataModel model = null!;
    UiDocument document;

    string name = "Ada";
    string password = "";
    int volume = 60;
    bool sound = true;
    string difficulty = "normal";
    string region = "europe";
    string notes = "";

    readonly List<Item> inventory = [new("potion", 3), new("arrow", 24), new("torch", 1)];
    readonly List<string> tags = ["rmlui", "oxylus", "csharp", "gamepad", "vulkan"];
    string said = "nothing said yet";

    int chipCount;
    bool stopInner;
    int outerClicks;
    int innerClicks;
    readonly List<string> log = [];

    string gameKeys = "";
    string gameMouse = "";
    string gamePad = "";
    int gameClicks;
    bool isMouseLocked;
    readonly List<string> scrollLines = [];

    public override void OnStart()
    {
        Ui.LoadFontFace("Fonts/FiraSans-Regular.ttf");
        Ui.LoadFontFace("Fonts/FiraSans-Bold.ttf");
        Ui.LoadFontFace("Fonts/FiraMono-Regular.ttf");

        for (var i = 1; i <= 40; i++)
        {
            scrollLines.Add($"line {i} of a panel wider and taller than its box, scroll it both ways");
        }

        // the model goes before the document, which binds to it as it loads
        model = Ui.CreateDataModel(World, "showcase");
        BindForm();
        BindData();
        BindElements();
        BindInput();

        document = Ui.LoadDocument(World, "UI/showcase.rml");
        document.Show();
        ListenToElements();
        Write("showcase loaded");
    }

    public override void OnStop()
    {
        if (isMouseLocked)
        {
            Input.SetRelativeMouse(false);
        }
    }

    public override void OnUpdate(float deltaTime)
    {
        if (isMouseLocked && Input.IsKeyPressed(ScanCode.Escape))
        {
            isMouseLocked = false;
            Input.SetRelativeMouse(false);
            model.Dirty("lock_state");
        }

        if (Input.IsMousePressed(MouseCode.Left))
        {
            gameClicks++;
            model.Dirty("game_clicks");
        }

        var keys = new List<string>();
        foreach (var (key, label) in new[] {
            (ScanCode.W, "W"), (ScanCode.A, "A"), (ScanCode.S, "S"), (ScanCode.D, "D"), (ScanCode.Space, "Space"),
            (ScanCode.Up, "Up"), (ScanCode.Escape, "Escape"), (ScanCode.Return, "Return") })
        {
            if (Input.IsKeyHeld(key))
            {
                keys.Add(label);
            }
        }

        Show(ref gameKeys, keys.Count == 0 ? "none held" : string.Join(" ", keys), "game_keys");

        var buttons = new List<string>();
        foreach (var (button, label) in new[] { (MouseCode.Left, "left"), (MouseCode.Middle, "middle"), (MouseCode.Right, "right") })
        {
            if (Input.IsMouseHeld(button))
            {
                buttons.Add(label);
            }
        }

        Show(ref gameMouse, buttons.Count == 0 ? "no buttons held" : string.Join(" ", buttons) + " held", "game_mouse");

        Span<Gamepad> pads = stackalloc Gamepad[4];
        var padCount = Math.Min(Input.GetGamepads(pads), pads.Length);
        var pad = "none connected";
        if (padCount > 0)
        {
            var stick = new Vector2(pads[0].Axis(GamepadAxisCode.AxisLeftX), pads[0].Axis(GamepadAxisCode.AxisLeftY));
            pad = string.Create(CultureInfo.InvariantCulture,
                $"left stick {stick.X:F1} {stick.Y:F1}, A {(pads[0].IsHeld(GamepadButtonCode.South) ? "held" : "up")}, " +
                $"B {(pads[0].IsHeld(GamepadButtonCode.East) ? "held" : "up")}, d-pad down {(pads[0].IsHeld(GamepadButtonCode.DPadDown) ? "held" : "up")}");
        }

        Show(ref gamePad, pad, "game_pad");
    }

    void BindForm()
    {
        model.Bind("name", () => name, value => name = value);
        model.Bind("password", () => password, value =>
        {
            password = value;
            model.Dirty("password_length");
        });
        model.Bind("password_length", () => password.Length);
        model.Bind("volume", () => volume, value => volume = value);
        model.Bind("sound", () => sound, value => sound = value);
        model.Bind("difficulty", () => difficulty, value => difficulty = value);
        model.Bind("region", () => region, value => region = value);
        model.Bind("notes", () => notes, value =>
        {
            notes = value;
            model.Dirty("notes_length");
        });
        model.Bind("notes_length", () => notes.Length);
        model.BindEvent("reset_form", (e, args) =>
        {
            (name, password, volume, sound, difficulty, region, notes) = ("Ada", "", 60, true, "normal", "europe", "");
            model.DirtyAll();
            Write("form reset");
        });
    }

    void BindData()
    {
        model.BindList("inventory", () => inventory, fields => fields
            .Add("name", item => item.Name)
            .Add("count", item => item.Count));
        model.BindList("tags", () => tags);
        model.Bind("said", () => said);

        model.BindEvent("use_item", (e, args) =>
        {
            var item = inventory[(int)args.GetInteger(0)];
            item.Count--;
            if (item.Count <= 0)
            {
                inventory.Remove(item);
            }

            model.Dirty("inventory");
            Write($"used a {item.Name}, {Math.Max(item.Count, 0)} left");
        });
        model.BindEvent("add_one", (e, args) =>
        {
            inventory[(int)args.GetInteger(0)].Count++;
            model.Dirty("inventory");
        });
        model.BindEvent("add_item", (e, args) =>
        {
            inventory.Add(new Item(ItemNames[inventory.Count % ItemNames.Length], 1 + inventory.Count % 4));
            model.Dirty("inventory");
        });
        model.BindEvent("clear_items", (e, args) =>
        {
            inventory.Clear();
            model.Dirty("inventory");
        });
        model.BindEvent("shuffle_tags", (e, args) =>
        {
            tags.Add(tags[0]);
            tags.RemoveAt(0);
            model.Dirty("tags");
        });
        model.BindEvent("say", (e, args) =>
        {
            said = string.Join(" ", System.Linq.Enumerable.Repeat(args.GetString(0), (int)args.GetInteger(1))) +
                   $" (from a {e.Type} event, {args.Count} arguments)";
            model.Dirty("said");
        });
    }

    void BindElements()
    {
        model.Bind("stop_inner", () => stopInner, value => stopInner = value);
        model.Bind("outer_clicks", () => outerClicks);
        model.Bind("inner_clicks", () => innerClicks);
        model.BindList("log", () => log);
    }

    void BindInput()
    {
        model.Bind("game_keys", () => gameKeys);
        model.Bind("game_mouse", () => gameMouse);
        model.Bind("game_pad", () => gamePad);
        model.Bind("game_clicks", () => gameClicks);
        model.Bind("lock_state", () => isMouseLocked ? "locked, press Escape" : "free");
        model.BindList("scroll_lines", () => scrollLines);
    }

    void ListenToElements()
    {
        var chips = document.GetElementById("chips");
        var target = document.GetElementById("target");

        document.GetElementById("add-chip").AddEventListener("click", e =>
        {
            var chip = chips.AppendChild("div");
            chip.SetClass("chip", true);
            chip.SetInnerRml($"chip {++chipCount}");
            target.SetInnerRml($"appended chip {chipCount}, its parent is #{chip.Parent.GetAttribute("id")}");
        });

        // one listener on the container, the chip that was clicked is the event's target
        chips.AddEventListener("click", e =>
        {
            if (e.Target.IsValid && e.Target.HasClass("chip"))
            {
                var text = e.Target.InnerRml;
                e.Target.Remove();
                target.SetInnerRml($"removed {text} from inside its own click");
            }
        });

        document.GetElementById("count-chips").AddEventListener("click", e =>
            target.SetInnerRml($"QueryAll(\".chip\") found {chips.QueryAll(".chip").Length}"));

        document.GetElementById("focus-name").AddEventListener("click", e =>
        {
            var isFocused = document.GetElementById("name").Focus();
            target.SetInnerRml($"Focus() on the name field returned {isFocused}");
        });

        document.GetElementById("toggle-class").AddEventListener("click", e =>
        {
            target.SetClass("highlight", !target.HasClass("highlight"));
            target.SetInnerRml($"HasClass(\"highlight\") is now {target.HasClass("highlight")}");
        });

        document.GetElementById("read-property").AddEventListener("click", e =>
        {
            var panel = document.GetElementById("panel");
            target.SetInnerRml(
                $"#panel width {panel.GetProperty("width")}, border-radius {panel.GetProperty("border-top-left-radius")}, " +
                $"display {panel.GetProperty("display")}");
        });

        var inspector = document.GetElementById("inspector");
        inspector.AddEventListener("keydown", e =>
        {
            var modifiers = (e.Ctrl ? "ctrl " : "") + (e.Shift ? "shift " : "") + (e.Alt ? "alt " : "") + (e.Meta ? "meta " : "");
            inspector.SetInnerRml($"keydown {e.Key} {modifiers}");
            Write($"keydown {e.Key} {modifiers}");
        });
        inspector.AddEventListener("mousedown", e =>
        {
            inspector.SetInnerRml(string.Create(CultureInfo.InvariantCulture, $"mousedown button {e.Button} at {e.Mouse.X:F0}, {e.Mouse.Y:F0}"));
            Write($"mousedown button {e.Button}");
        });
        inspector.AddEventListener("mousescroll", e =>
        {
            inspector.SetInnerRml(string.Create(CultureInfo.InvariantCulture, $"wheel {e.Wheel.X:F2}, {e.Wheel.Y:F2}"));
            // the page would scroll too
            e.StopPropagation();
        });

        document.GetElementById("outer").AddEventListener("click", e =>
        {
            outerClicks++;
            model.Dirty("outer_clicks");
        });
        document.GetElementById("inner").AddEventListener("click", e =>
        {
            innerClicks++;
            model.Dirty("inner_clicks");
            if (stopInner)
            {
                e.StopPropagation();
            }
        });

        document.GetElementById("lock-mouse").AddEventListener("click", e =>
        {
            isMouseLocked = true;
            Input.SetRelativeMouse(true);
            model.Dirty("lock_state");
        });
    }

    void Show(ref string field, string value, string variable)
    {
        if (field != value)
        {
            field = value;
            model.Dirty(variable);
        }
    }

    void Write(string line)
    {
        log.Insert(0, line);
        if (log.Count > 30)
        {
            log.RemoveAt(log.Count - 1);
        }

        model.Dirty("log");
    }
}
