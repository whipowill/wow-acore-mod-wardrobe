# Wardrobe for AzerothCore

An AzerothCore module for allowing players to appear as any race they wish. Also allows on-demand faction, race, and name changes.

The appearance mirage will reset on logout.

## Usage

Customize your appearance, until you log out:

```
.look <male|female> // same race, new gender
.look <race> // new race, same gender
.look <race> [male|female] // new race, new gender
.look <race> [male|female] <skin> <face> <hair> <color> <facial> // set number values for params

.look <skin> <face> <hair> <color> <facial> // change number values of current form
.look hair|color|face|skin|beard [number] // change just that part
.look info // view your current numbers

.look random // random appearance
.look reset // go back to your real look

.look help // get list of options
```

Initiate on-demand faction, race, and name changes:

```
// initiate GM actions
.changerace
.changefaction
.changename

// cancel GM actions
.changerace cancel
.changefaction cancel
.changename cancel
```

These GM actions are off by default in the server config file.

## License

Released under the [GNU Affero General Public License v3.0](LICENSE) (AGPL-3.0), like most AzerothCore modules.

## External Links

- [AzerothCore](https://www.azerothcore.org/) - the server this module is written for
- [AzerothCore module guide](https://www.azerothcore.org/wiki/create-a-module) - how modules work
- [GM commands](https://www.azerothcore.org/wiki/gm-commands) - the commands the race, faction and name change commands mirror (`.character changerace`, `.character changefaction`, `.character rename`)
