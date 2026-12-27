# Wardrobe for AzerothCore

An AzerothCore module for allowing players to appear as any race they wish. Also allows on-demand faction, race, and name changes.

The appearance mirage will reset on logout.

## Usage

Customize your appearance, until you log out:

```
.wardrobe <male|female> // same race, new gender
.wardrobe <race> // new race, same gender
.wardrobe <race> [male|female] // new race, new gender
.wardrobe <race> [male|female] <skin> <face> <hair> <color> <facial> // set number values for params

.wardrobe <skin> <face> <hair> <color> <facial> // change number values of current form
.wardrobe hair|color|face|skin|beard [number] // change just that part
.wardrobe info // view your current numbers

.wardrobe random // random appearance
.wardrobe reset // go back to your real look

.wardrobe help // get list of options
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
