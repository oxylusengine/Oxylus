# Assets, files and materials

Referencing assets
- An asset is a uuid. Everywhere a tool takes `asset` you can pass the uuid or the path of its file (`Assets/Props/crate.glb`, absolute, or `assets_dir/Props/crate.glb`). A material or particle system created in the editor is addressed by the path `asset_create` returned, `.oxasset` is optional.
- `asset_list` filters by `type`, `path_prefix` and `loaded_only`. A model's materials and textures have no file, they show as `model path#slot name`, so take their uuid from `asset_get` on the model.
- Component fields like `MeshComponent.material_uuid` take a uuid or an asset path in `entity_update`.

Moving files
- Never move, rename or delete asset files with a shell. `file_move` and `file_delete` carry the `.oxasset` sidecar and the registry with the file, so uuids and every reference to them survive. `file_delete` refuses while a loaded asset under the path is still in use, `force` deletes the files anyway, assets still in use then stay registered until the editor restarts.
- `file_move {from, to}` moves into `to` when that is an existing folder, otherwise `to` is the new full path, so it renames too.
- `file_list` shows `file size uuid type`, with `-` for a file that is not an asset, `file_mkdir` creates folders, `file_open` does what a double-click does.

Importing
- `asset_import {path}` imports a source file inside the asset directory right away and returns its uuid. It runs on the editor thread, so a big model stalls the editor until it finishes.

Creating and assigning a material
1. `asset_create {type:"Material", path:"Assets/Materials/red"}` returns the uuid.
2. `asset_update {asset:"Assets/Materials/red", material:{albedo_color:[0.8,0.1,0.1,1], roughness_factor:0.4}}`.
3. `asset_save {asset:"Assets/Materials/red"}` writes it. Edits stay in memory until then.
4. `entity_update` with `set:{MeshComponent:{material_uuid:"Assets/Materials/red"}}` assigns it.

Material fields
- `asset_get` shows every field in the shape `asset_update` takes, and the `material` argument's schema describes them. A patch changes only the fields you send, an unknown field, a wrong type or a value out of range is an error.
- Colors and uvs are arrays, `alpha_mode`, `sampling_mode` and `shading_model` are names such as `"Mask"`.
- Texture slots (`albedo_texture`, `normal_texture`, ...) take a texture asset's uuid or path, null clears the slot.
- Glass uses `transmission_factor`, `ior`, `thickness_factor` and the `attenuation_` fields. Water uses `shading_model:"Water"` and the `water_` fields.

Particle systems and cinematics
- `asset_create` with type `ParticleSystem` or `Cinematic`. `asset_get` shows the whole document as json and `asset_update {asset, document}` replaces all of it, as an object or a string. The document is parsed first, a bad one changes nothing.
- A particle or cinematic editor panel that has the asset open keeps a working copy and can overwrite your change.
- `asset_update` is not undoable, the editor's undo only covers scenes.

Loading and references
- `asset_load` loads an asset and holds it for MCP. `asset_load {unload:true}` lets go of that, never of a reference the editor or a scene holds. MCP lets go of everything when the project changes or the server stops. `asset_update` on an unloaded asset loads it the same way.
- `asset_list loaded_only` before and after shows what is held.

Thumbnails
- `asset_thumbnail {asset, size}` returns a PNG of a model, a material on a sphere or a texture. Other types have none. Models and materials render on a later frame of the editor, so it waits a moment.
