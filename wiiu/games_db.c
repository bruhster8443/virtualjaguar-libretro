/* What the game list shows about each game.  Genres, years and cover names
 * follow the libretro database; the descriptions are our own. */
#include "games_db.h"

#include <ctype.h>
#include <string.h>

static const struct game_info games[] = {
   { "AirCars", "Combat", "1997", "Drive a hovering tank across alien islands and wipe out every enemy base.", "Aircars (World)" },
   { "Alien vs Predator", "Shooter", "1994", "Stalk a dark space station as a Marine, an Alien or a Predator.", "Alien vs Predator (World)" },
   { "Arena Football '95", "Sports", "2006", "Fast indoor football. Finished too late for stores, sold years later.", "Arena Football '95 (World)" },
   { "Atari Karts", "Racing", "1995", "Colorful kart racing with power-ups and a champion to beat in each cup.", "Atari Karts (World)" },
   { "Attack of the Mutant Penguins", "Strategy", "1996", "Alien penguins want to tip the scales of doom. Trap and bash them first.", "Attack of the Mutant Penguins (World)" },
   { "Baldies", "Strategy", "1995", "Lead a tribe of bald builders and inventors against their hairy rivals.", NULL },
   { "Barkley Shut Up and Jam", "Sports", "Prototype", "Two-on-two street basketball with Charles Barkley. Never released.", "Barkley Shut Up and Jam (World)" },
   { "Battlemorph", "Shooter", "1995", "The sequel to Cybermorph: fly, tunnel and dive to free whole worlds.", NULL },
   { "BattleSphere", "Space Sim", "2000", "Cockpit space battles between seven races, famous for linked multiplayer.", "BattleSphere (World)" },
   { "BattleSphere Gold", "Space Sim", "2002", "BattleSphere with extras: cockpit space battles between seven races.", "BattleSphere Gold (World)" },
   { "Blue Lightning", "Shooter", "1995", "Jet fighter missions flown low and fast over scaling scenery.", NULL },
   { "Brain Dead 13", "Adventure", "1996", "Escape a mad castle in this cartoon where every wrong move is fatal.", NULL },
   { "Breakout 2000", "Arcade", "1996", "The brick-smashing classic tilted into 3D, with two-player matches.", "Breakout 2000 (USA, Europe)" },
   { "Brett Hull Hockey", "Sports", "Prototype", "Ice hockey from a low 3D camera. Never officially released.", "Brett Hull Hockey (World)" },
   { "Brutal Sports Football", "Sports", "1994", "Football without rules: tackle, punch and use weapons to win.", "Brutal Sports Football (World)" },
   { "Bubsy in Fractured Furry Tales", "Platform", "1994", "The wisecracking bobcat runs through fairy tales gone wrong.", "Bubsy in - Fractured Furry Tales (World)" },
   { "Cannon Fodder", "Strategy", "1995", "Guide a tiny squad through missions where every recruit has a name.", "Cannon Fodder (World)" },
   { "Checkered Flag", "Racing", "1994", "Open-wheel racing in flat-shaded 3D, with weather and car setup.", "Checkered Flag (World)" },
   { "Club Drive", "Racing", "1994", "Race and play tag with toy-like cars in open 3D playgrounds.", "Club Drive (World)" },
   { "Cybermorph", "Shooter", "1993", "Fly a shape-shifting ship over 3D planets to recover stolen pods.", "Cybermorph (World) (Rev A)" },
   { "Defender 2000", "Shoot'em Up", "1996", "Protect the humans from alien kidnappers in Jeff Minter's remake.", "Defender 2000 (World)" },
   { "Doom", "Shooter", "1994", "Blast through demon-filled bases on Mars, smooth and full screen.", "Doom (World)" },
   { "Double Dragon V: The Shadow Falls", "Fighting", "1995", "The Lee brothers go one-on-one in a cartoon tournament fighter.", "Double Dragon V - The Shadow Falls (World)" },
   { "Dragon: The Bruce Lee Story", "Fighting", "1994", "Fight through scenes from the movie about Bruce Lee's life.", "Dragon - The Bruce Lee Story (World)" },
   { "Dragon's Lair", "Adventure", "1995", "Guide Dirk the Daring past deadly traps in the animated classic.", NULL },
   { "Evolution: Dino Dudes", "Puzzle", "1993", "Lead cavemen past dinosaurs and traps, inventing as they go.", "Evolution - Dino Dudes (World)" },
   { "Fever Pitch Soccer", "Sports", "1995", "Arcade soccer with star players who each have a special skill.", "Fever Pitch Soccer (World) (En,Fr,De,Es,It)" },
   { "Fight for Life", "Fighting", "1996", "3D fighting for a second chance at life. Win moves from the beaten.", "Fight for Life (USA, Europe)" },
   { "Flashback: The Quest for Identity", "Platform", "1995", "Conrad lost his memory. Run, climb and shoot to uncover a plot.", "Flashback - The Quest for Identity (World) (En,Fr)" },
   { "Flip Out!", "Puzzle", "1995", "Flip colored tiles through the air to match them, with silly aliens.", "Flip Out! (World)" },
   { "Frog Feast", "Arcade", "Homebrew", "Two frogs, one pond: catch more flies than your rival.", "Frog Feast (World)" },
   { "Highlander: The Last of the MacLeods", "Adventure", "1995", "Explore a ruined future as Quentin MacLeod, sword in hand.", NULL },
   { "Hover Strike", "Shooter", "1995", "Pilot an armed hovercraft over hostile ground, day and night.", "Hover Strike (World)" },
   { "Hover Strike: Unconquered Lands", "Shooter", "1995", "The hovercraft war returns on CD with new and smoother terrain.", NULL },
   { "Hyper Force", "Platform", "2000", "Run and gun through an alien-held complex, buying better weapons.", "Hyper Force (World)" },
   { "I-War", "Shooter", "1995", "Drive a tank inside a computer and clear out its viruses.", "I-War (USA, Europe)" },
   { "International Sensible Soccer", "Sports", "1995", "Tiny players, a big pitch and very quick passing.", "International Sensible Soccer (World)" },
   { "Iron Soldier", "Shooter", "1994", "Walk a giant robot through a 3D city and flatten it mission by mission.", "Iron Soldier (World)" },
   { "Iron Soldier 2", "Shooter", "1997", "The giant robot is back with new weapons and textured cities.", "Iron Soldier 2 (World)" },
   { "Kasumi Ninja", "Fighting", "1994", "A bloody tournament with digitized fighters on a cursed island.", "Kasumi Ninja (World)" },
   { "Missile Command 3D", "Shooter", "1995", "Defend cities from falling missiles: original, 3D or virtual mode.", "Missile Command 3D (World)" },
   { "Myst", "Adventure", "1995", "Explore a silent island full of strange machines and linking books.", NULL },
   { "Native", "Shoot'em Up", "Prototype", "A glossy side-scrolling shooter demo that never became a full game.", "Native (World) (Proto)" },
   { "NBA Jam: Tournament Edition", "Sports", "1996", "Two-on-two basketball with flaming balls and impossible dunks.", "NBA Jam - Tournament Edition (USA, Europe)" },
   { "Phase Zero", "Shooter", "2002", "Hovercraft combat over smooth voxel hills, from an unfinished game.", "Phase Zero (World)" },
   { "Pinball Fantasies", "Pinball", "1995", "Four themed tables with ramps, bonus modes and tough goals.", "Pinball Fantasies (World)" },
   { "Pitfall: The Mayan Adventure", "Platform", "1995", "Pitfall Harry's son swings through the jungle to save his father.", "Pitfall - The Mayan Adventure (USA, Europe)" },
   { "Power Drive Rally", "Racing", "1995", "Top-down rally racing through snow, mud and night stages.", "Power Drive Rally (World)" },
   { "Primal Rage", "Fighting", "1995", "Giant dinosaurs and apes fight for a ruined Earth.", NULL },
   { "Protector", "Shoot'em Up", "2002", "Guard the people below from alien raiders in a fast side-scroller.", "Protector (World)" },
   { "Protector: Special Edition", "Shoot'em Up", "2002", "An expanded Protector with new enemies, bosses and levels.", "Protector - Special Edition (World)" },
   { "Raiden", "Shoot'em Up", "1993", "Vertical arcade shooting with big bombs, alone or with a friend.", "Raiden (World)" },
   { "Rayman", "Platform", "1995", "The limbless hero punches and glides to free the caged Electoons.", "Rayman (World)" },
   { "Ruiner Pinball", "Pinball", "1995", "Two giant tables: a nuclear war and a haunted tower.", "Ruiner Pinball (USA, Europe)" },
   { "Skyhammer", "Shooter", "2000", "Dogfight between the towers of a textured 3D city of the future.", "Skyhammer (World)" },
   { "Soccer Kid", "Platform", "2000", "Cross the world with a football as your only weapon.", "Soccer Kid (World)" },
   { "Space Ace", "Adventure", "1995", "Dodge, dive and shoot through an animated rescue mission.", NULL },
   { "Space War 2000", "Shooter", "2001", "Split-screen space duels with ships you upgrade between fights.", "Space War 2000 (World)" },
   { "Super Burnout", "Racing", "1995", "Very fast motorcycle racing on twisting roads around the world.", "Super Burnout (World)" },
   { "Supercross 3D", "Racing", "1995", "Motocross in packed stadiums, with jumps and digitized riders.", "Supercross 3D (USA, Europe)" },
   { "Syndicate", "Strategy", "1995", "Run a ruthless company and its four cyborg agents to rule the world.", "Syndicate (World)" },
   { "Tempest 2000", "Shoot'em Up", "1994", "Jeff Minter's tube shooter: blinding colors and a techno soundtrack.", "Tempest 2000 (World)" },
   { "Thea Realm Fighters", "Fighting", "Prototype", "Digitized martial artists in an unfinished tournament fighter.", "Thea Realm Fighters (USA) (Proto 1)" },
   { "Theme Park", "Simulation", "1995", "Build rides, hire staff and price the fries in your own park.", "Theme Park (World)" },
   { "Tiny Toon Adventures", "Platform", "Prototype", "Cartoon platforming with the Tiny Toons. Never released.", "Tiny Toon Adventures (USA) (Proto)" },
   { "Total Carnage", "Shooter", "2005", "Twin commandos against an army, in the arcade shooter's home version.", "Total Carnage (World)" },
   { "Towers II: Plight of the Stargazer", "RPG", "1996", "Explore a wizard's tower in first person, with real-time combat.", "Towers II - Plight of the Stargazer (USA, Europe)" },
   { "Trevor McFur in the Crescent Galaxy", "Shoot'em Up", "1993", "A feline officer shoots his way across the moons of a lost galaxy.", "Trevor McFur in the Crescent Galaxy (World)" },
   { "Troy Aikman NFL Football", "Sports", "1995", "Pro football with a play editor and team management.", "Troy Aikman NFL Football (World)" },
   { "Ultra Vortek", "Fighting", "1995", "Rival gangs fight for a mystic tablet, with brutal finishing moves.", "Ultra Vortek (World)" },
   { "Val d'Isere Skiing and Snowboarding", "Sports", "1994", "Ski or snowboard down the slopes of the French Alps.", "Val d'Isere Skiing and Snowboarding (World)" },
   { "Vid Grid", "Puzzle", "1995", "Put scrambled music videos back together while they play.", NULL },
   { "White Men Can't Jump", "Sports", "1995", "Two-on-two street basketball with trash talk and money on the line.", "White Men Can't Jump (USA, Europe)" },
   { "Wolfenstein 3D", "Shooter", "1994", "Shoot your way out of a castle in one of the first great FPS games.", "Wolfenstein 3D (World)" },
   { "World Tour Racing", "Racing", "1997", "Formula racing on real-style circuits, alone or split-screen.", NULL },
   { "Worms", "Strategy", "1998", "Teams of worms take turns blowing each other off the map.", "Worms (World)" },
   { "Zero 5", "Shoot'em Up", "1997", "Intense 3D space combat to music, with waves from every side.", "Zero 5 (World)" },
   { "Zool 2", "Platform", "1994", "The ninja from the Nth dimension leaps through candy-bright levels.", "Zool 2 (World)" },
   { "Zoop", "Puzzle", "1996", "Shapes close in from four sides. Shoot matching colors to hold on.", "Zoop (USA, Europe)" }
};

/* Other names these go by, and ones too short to match by their start. */
static const struct { const char *name, *title; } also[] = {
   { "Brutal Sports FootBall", "Brutal Sports Football" },
   { "Bubsy in - Fractured Furry Tales", "Bubsy in Fractured Furry Tales" },
   { "Bubsy", "Bubsy in Fractured Furry Tales" },
   { "AvP", "Alien vs Predator" },
   { "Dino Dudes", "Evolution: Dino Dudes" },
   { "Flashback", "Flashback: The Quest for Identity" },
   { "Highlander", "Highlander: The Last of the MacLeods" },
   { "NBA Jam TE", "NBA Jam: Tournament Edition" },
   { "NBA Jam", "NBA Jam: Tournament Edition" },
   { "Pitfall", "Pitfall: The Mayan Adventure" },
   { "Sensible Soccer", "International Sensible Soccer" },
   { "Towers II", "Towers II: Plight of the Stargazer" },
   { "Trevor McFur", "Trevor McFur in the Crescent Galaxy" },
   { "Ultra Vortex", "Ultra Vortek" },
   { "Protector SE", "Protector: Special Edition" }
};

/* Letters and digits only, lower case, up to a "(USA)" or "[!]". */
static void plain(char *out, size_t size, const char *in)
{
   size_t n = 0;
   const char *dot = strrchr(in, '.');

   if (dot && (strlen(dot) > 4 || strchr(dot, ' ')))
      dot = NULL;                /* not an extension */
   for (; *in && in != dot && *in != '(' && *in != '[' && n + 1 < size; in++)
      if (isalnum((unsigned char)*in))
         out[n++] = (char)tolower((unsigned char)*in);
   out[n] = '\0';
}

static const struct game_info *by_title(const char *title)
{
   size_t i;
   for (i = 0; i < sizeof(games) / sizeof(games[0]); i++)
      if (!strcmp(games[i].title, title))
         return &games[i];
   return NULL;
}

const struct game_info *games_db_find(const char *file_name)
{
   char want[128], have[128];
   const struct game_info *best = NULL;
   size_t i, longest = 0;

   plain(want, sizeof(want), file_name);
   for (i = 0; i < sizeof(also) / sizeof(also[0]); i++)
   {
      plain(have, sizeof(have), also[i].name);
      if (!strcmp(want, have))
         return by_title(also[i].title);
   }
   for (i = 0; i < sizeof(games) / sizeof(games[0]); i++)
   {
      size_t n;
      plain(have, sizeof(have), games[i].title);
      n = strlen(have);
      if (!strcmp(want, have))
         return &games[i];
      /* "Rayman v1.1 fixed": the title and then something else, but not a
       * number, which would make it another game. */
      if (n >= 6 && n > longest && !strncmp(want, have, n)
          && !isdigit((unsigned char)want[n]))
      {
         best = &games[i];
         longest = n;
      }
   }
   return best;
}
