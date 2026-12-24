# Firmware symbols

`osos-2.0.5.h` and `osos-2.0.5.ld` name Apple's functions, data, hook sites, struct offsets and resources in OSOS 2.0.5. Both files are generated in [RepriseOS/reversing](https://github.com/RepriseOS/reversing). `reversing.lock` names the reversing commit they come from. The [eApp SDK](https://github.com/RepriseOS/eapp-sdk) carries the same header from the same commit.

Use the header names for Apple addresses, offsets and resource ids. Add missing names to reversing. Third-party extensions can also bind raw addresses.

## Checking code

`names.py` comes from reversing with the header and lists Apple values written as numbers:

```sh
python3 rvx-sdk/names.py --header rvx-sdk/osos-2.0.5.h path/to/extension
```

The [reversing symbols guide](https://github.com/RepriseOS/reversing/blob/main/docs/symbols.md#checking-code) lists what it reports and how an allow file exempts vendored code. Use `--warn` to list findings without failing the build.

## Adding a name

1. Add the function, data, site, offset or resource to `symbols/osos-2.0.5/` in reversing, as its [symbols guide](https://github.com/RepriseOS/reversing/blob/main/docs/symbols.md) describes.
2. Once the reversing PR merges, the Refresh firmware symbols workflow opens a PR in RepriseOS/repriseos and one in RepriseOS/eapp-sdk. Both copy the files of the same reversing commit.
3. Extensions and homebrew get their SDK update once both SDKs are on that commit.

Never edit the generated files by hand. CI rejects files that differ from the pinned commit.

## Updating by hand

From the root of the RepriseOS repository:

| Command | Does |
|---|---|
| `python3 tools/firmware_symbols.py rvx-sdk/reversing.lock check` | compares the files with the pinned commit |
| `python3 tools/firmware_symbols.py rvx-sdk/reversing.lock update --revision <commit>` | copies the files of another commit and lists the added, removed and changed names |

`--source <reversing checkout>` reads a local checkout instead of GitHub.

## Firmware symbol migration

These names changed when the SDK moved to the reversing files. Use the matching ADDR_ macro for a function or data address. Keep public RV_SITE_ IDs unchanged, even if a firmware site was renamed. Raw hook manifests use the generated SITE_ name as a string and ADDR_ for a vtable target. Keep the expected instruction word for a call.

CpuSpeed_Boost and CpuSpeed_Apply return a 32-bit value. Callers that only request a change can discard it. Read the CPU state array at the named byte offset divided by the word size. GameUserList starts with an Array. Use Array_storage for its storage pointer. Read controller fields through the concrete controller layout. There is no generic ScreenController_screen field.

To test a candidate SDK, run `make SDK=/absolute/path/to/rvx-sdk` and `make check SDK=/absolute/path/to/rvx-sdk` in the extensions checkout. Use the same commands with the root of the standalone eApp SDK for a Homebrew project that provides those targets.

| Old name | New name |
|---|---|
| AlbumsController_layout | AlbumsScreenController_layout |
| AlbumsController_screen_definition | AlbumsScreenController_screen_definition |
| ArtistsController_layout | ArtistsScreenController_layout |
| ArtistsController_screen_definition | ArtistsScreenController_screen_definition |
| AudiobooksController_layout | AudiobooksScreenController_layout |
| AudiobooksController_screen_definition | AudiobooksScreenController_screen_definition |
| Battery_IsHighLoadActive | Battery_IsPmuReg1aBit0Set |
| Battery_ReadRawAdc | Battery_ReadAdc |
| DiskModeController_bytes | DiskModeScreenController_bytes |
| DiskModeController_screen_definition | DiskModeScreenController_screen_definition |
| ExtrasMenuController_bytes | ExtrasMenuScreenController_bytes |
| ExtrasMenuController_screen_definition | ExtrasMenuScreenController_screen_definition |
| GameMetadata_LibraryCopyTableString | GameMetadata_LibraryCopyEQPresetName |
| GameMetadata_LibraryGetConstant | GameMetadata_LibraryGetEQPresetCount |
| GameMetadata_LibrarySetOrderMode0 | GameMetadata_LibrarySetGenreOrder |
| GameMetadata_LibrarySetOrderMode1 | GameMetadata_LibrarySetArtistOrder |
| GameMetadata_LibrarySetOrderMode2 | GameMetadata_LibrarySetComposerOrder |
| GameMetadata_LibrarySetOrderMode3 | GameMetadata_LibrarySetAlbumOrder |
| GameMetadata_LibrarySetOrderMode4 | GameMetadata_LibrarySetTitleOrder |
| GameMetadata_LibrarySetOrderMode5 | GameMetadata_LibrarySetDatabaseOrder |
| GameMetadata_PhotoAlbumGetByte27 | GameMetadata_PhotoAlbumGetPlayMusic |
| GameMetadata_PlaylistIsLibrary | GameMetadata_PlaylistIsOnTheGo |
| GameMetadata_TrackHasRecordFlag1C40 | GameMetadata_TrackHasArtworkFlag |
| GameMetadata_TrackHasRecordFlag8F01 | GameMetadata_TrackHasPodcastFlag |
| GameMetadata_TrackHasRecordFlag8F10 | GameMetadata_TrackHasLyricsFlag |
| GameUser_CopyDateA | GameUser_CopyDateAdded |
| GameUser_CopyDateB | GameUser_CopyDateModified |
| GameUser_date_a | GameUser_date_added |
| GameUser_date_b | GameUser_date_modified |
| GamesMenuController_Deactivate | GamesMenuScreenController_Deactivate |
| GeniusController_layout | GeniusScreenController_layout |
| GeniusController_screen_definition | GeniusScreenController_screen_definition |
| ITunesUEpisodesController_layout | ITunesUEpisodesScreenController_layout |
| ITunesUEpisodesController_screen_definition | ITunesUEpisodesScreenController_screen_definition |
| MainMediaMenuController_bytes | MainMediaMenuScreenController_bytes |
| MainMediaMenuController_screen_definition | MainMediaMenuScreenController_screen_definition |
| MainMediaMenu_DispatchAction | VideosMenu_DispatchAction |
| MoviesController_layout | MoviesScreenController_layout |
| MoviesController_screen_definition | MoviesScreenController_screen_definition |
| NestedPlaylistsController_layout | NestedPlaylistsScreenController_layout |
| NestedPlaylistsController_screen_definition | NestedPlaylistsScreenController_screen_definition |
| NestedVideoPlaylistsController_layout | NestedVideoPlaylistsScreenController_layout |
| NestedVideoPlaylistsController_screen_definition | NestedVideoPlaylistsScreenController_screen_definition |
| NowPlayingController_layout | MusicNowPlayingScreenController_layout |
| NowPlayingController_screen_definition | MusicNowPlayingScreenController_screen_definition |
| NowPlaying_DispatchAction | MusicNowPlaying_DispatchAction |
| PodcastEpisodesController_layout | PodcastEpisodesScreenController_layout |
| PodcastEpisodesController_screen_definition | PodcastEpisodesScreenController_screen_definition |
| Power_ActivityFlags | CpuSpeed_state[CpuSpeedState_requests / 4] |
| Power_ApplyClockProfile | CpuSpeed_Apply |
| Power_AudioLimit | CpuSpeed_state[CpuSpeedState_queue_level / 4] |
| Power_CurrentState | CpuSpeed_level |
| Power_RequestTimedPerformance | CpuSpeed_Boost |
| PtrArray_count | Array_count |
| PtrArray_items | Array_storage |
| RES_ExtrasPreview_Background_Template | RES_Background_Template |
| SITE_GamesMenuController_Deactivate_slot | SITE_GamesMenuScreenController_Deactivate_slot |
| SITE_ScreenController_Deactivate_slot | SITE_ResourceScreen_Deactivate_slot |
| SITE_SettingsMenuListController_Deactivate_slot | SITE_SettingsMenuListScreenController_Deactivate_slot |
| ScreenController_settings_model | SettingsMenuListController_settings_model |
| SettingsBacklight_SelectCurrentRow | EQSetting_SelectCurrentRow |
| SettingsMenuListController_Deactivate | SettingsMenuListScreenController_Deactivate |
| SettingsMenuListController_bytes | SettingsMenuListScreenController_bytes |
| SettingsMenuListController_screen_definition | SettingsMenuListScreenController_screen_definition |
| SongListController_layout | SongListScreenController_layout |
| SongListController_screen_definition | SongListScreenController_screen_definition |
| TVEpisodesController_layout | TVEpisodesScreenController_layout |
| TVEpisodesController_screen_definition | TVEpisodesScreenController_screen_definition |
| USBDevice_configuration_set | USBDevice_configuration_count |
