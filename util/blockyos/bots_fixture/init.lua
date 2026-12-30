-- SPDX-License-Identifier: MIT
-- Test world for test_bots.py. Bots stand still where the test puts them.
-- The test writes one JSON command at a time to `command` in the world folder.

local STAGE = vector.new(0, 60, 0)
local bots, revision = {}, 0

local function send(message)
	core.show_formspec("singleplayer", "blockyos:agent_result",
		type(message) == "string" and message or core.write_json(message))
end

local function send_characters()
	local objects = {}
	for id, object in pairs(core.object_refs) do
		local entity = object:get_luaentity()
		if entity and entity.name == "bots_fixture:bot" and entity.surface then
			objects[#objects + 1] = {surface = entity.surface, object = id}
		end
	end
	if #objects > 0 then send({type = "characters", objects = objects}) end
	core.log("action", "FIXTURE characters " .. #objects)
end

core.register_entity("bots_fixture:bot", {
	initial_properties = {
		visual = "mesh", mesh = "blockyos_character.glb", textures = {"blockyos_character_claude.png"},
		visual_size = {x = 1, y = 1}, physical = false, static_save = false,
		collisionbox = {-0.3, 0, -0.3, 0.3, 1.8, 0.3}, selectionbox = {-0.3, 0, -0.3, 0.3, 1.8, 0.3},
	},
	on_rightclick = function(self) send({type = "talk", surface = self.surface}) end,
	on_punch = function(self)
		send({type = "stop", surface = self.surface})
		return true
	end,
})

core.register_node("bots_fixture:board", {
	tiles = {"blockyos_planks.png"}, groups = {},
	on_rightclick = function() send('{"type":"place","kind":"bench","id":"job-1"}') end,
})

core.register_on_player_receive_fields(function(_, formname, fields)
	if formname ~= "blockyos:agent" then return end
	local message = core.parse_json(fields.json)
	if message.type == "agent_request" then
		core.log("action", "FIXTURE request " .. message.action)
		if message.action == "walk_to" then return true end -- Still walking.
		send(('{"type":"agent_result","surface":%d,"request":%d,"status":"ok","data":{}}')
			:format(message.surface, message.request))
		return true
	end
	if message.type == "agent_cancel" then core.log("action", "FIXTURE cancel " .. message.request) end
	if message.type ~= "world_state" then return true end
	revision = message.rev
	core.log("action", "FIXTURE world_state " .. revision .. " bytes " .. #fields.json)
	return true
end)

local commands = {}

function commands.stand(c)
	local player = core.get_player_by_name("singleplayer")
	player:set_pos(vector.add(STAGE, vector.new(c.pos[1], c.pos[2], c.pos[3])))
	player:set_look_horizontal(math.rad(c.yaw or 0))
	player:set_look_vertical(math.rad(c.pitch or 0))
end

function commands.bots(c)
	for _, object in ipairs(bots) do object:remove() end
	bots = {}
	for _, bot in ipairs(c.list) do
		local object = core.add_entity(vector.add(STAGE, vector.new(bot.pos[1], bot.pos[2], bot.pos[3])),
			"bots_fixture:bot")
		object:get_luaentity().surface = bot.surface
		bots[#bots + 1] = object
	end
	send_characters()
end

function commands.node(c)
	core.set_node(vector.add(STAGE, vector.new(c.pos[1], c.pos[2], c.pos[3])), {name = c.name})
end

function commands.send(c) send(c.json) end

core.register_on_joinplayer(function(player)
	local corner = vector.new(14, 8, 14)
	core.emerge_area(vector.subtract(STAGE, corner), vector.add(STAGE, corner), function(_, _, left)
		if left > 0 then return end
		for x = -14, 14 do
			for z = -14, 14 do
				core.set_node(vector.offset(STAGE, x, -1, z), {name = "blockyos:brick"})
				for y = 0, 5 do core.remove_node(vector.offset(STAGE, x, y, z)) end
			end
		end
		player:set_pos(STAGE)
		core.set_timeofday(0.5)
		send({type = "ready"})
		core.log("action", "FIXTURE ready")
	end)
end)

local path = core.get_worldpath() .. "/command"
core.register_globalstep(function()
	local file = io.open(path)
	if not file then return end
	local command = core.parse_json(file:read("*a"))
	file:close()
	os.remove(path)
	commands[command.type](command)
	core.log("action", "FIXTURE did " .. command.serial)
end)
